#include <ctype.h>
#include <regex.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define RE_MAX_GROUPS 16
#define RE_MAX_SLOTS  (RE_MAX_GROUPS * 2)
#define RE_MAX_INSTS  4096
#define RE_DUP_MAX    255
#define RE_MAX_DEPTH  64

enum re_op {
	OP_CHAR,
	OP_ANY,
	OP_CLASS,
	OP_BOL,
	OP_EOL,
	OP_SAVE,
	OP_SPLIT,
	OP_JMP,
	OP_MATCH,
};

struct re_inst {
	unsigned char op;
	unsigned char ch;
	unsigned short slot;
	int x;
	int y;
};

struct re_class {
	unsigned char bits[32];
};

struct re_prog {
	struct re_inst *insts;
	int ninst;
	int cap_inst;
	struct re_class *classes;
	int nclass;
	int cap_class;
	int cflags;
	size_t nsub;
};

struct re_parser {
	const char *p;
	struct re_prog *prog;
	int depth;
	int err;
};

static void class_set(struct re_class *cls, unsigned char c, bool icase)
{
	cls->bits[c >> 3] |= (unsigned char)(1U << (c & 7));
	if (icase) {
		unsigned char lo = (unsigned char)tolower(c);
		unsigned char hi = (unsigned char)toupper(c);

		cls->bits[lo >> 3] |= (unsigned char)(1U << (lo & 7));
		cls->bits[hi >> 3] |= (unsigned char)(1U << (hi & 7));
	}
}

static bool class_test(const struct re_class *cls, unsigned char c)
{
	return (cls->bits[c >> 3] & (1U << (c & 7))) != 0;
}

static int prog_reserve(struct re_prog *prog, int extra)
{
	if (prog->ninst + extra > RE_MAX_INSTS)
		return REG_ESPACE;
	if (prog->ninst + extra <= prog->cap_inst)
		return REG_OK;
	int ncap = prog->cap_inst ? prog->cap_inst * 2 : 64;

	while (ncap < prog->ninst + extra)
		ncap *= 2;
	if (ncap > RE_MAX_INSTS)
		ncap = RE_MAX_INSTS;
	struct re_inst *ni = realloc(prog->insts, (size_t)ncap * sizeof(*ni));

	if (!ni)
		return REG_ESPACE;
	prog->insts = ni;
	prog->cap_inst = ncap;
	return REG_OK;
}

static int prog_emit(struct re_prog *prog, struct re_inst inst)
{
	if (prog_reserve(prog, 1) != REG_OK)
		return -1;
	prog->insts[prog->ninst] = inst;
	return prog->ninst++;
}

static int prog_add_class(struct re_prog *prog, const struct re_class *cls)
{
	if (prog->nclass == prog->cap_class) {
		int ncap = prog->cap_class ? prog->cap_class * 2 : 8;
		struct re_class *nc = realloc(prog->classes, (size_t)ncap * sizeof(*nc));

		if (!nc)
			return -1;
		prog->classes = nc;
		prog->cap_class = ncap;
	}
	prog->classes[prog->nclass] = *cls;
	return prog->nclass++;
}

static void prog_shift_targets(struct re_prog *prog, int from, int to, int delta)
{
	for (int i = from; i < to; i++) {
		if (prog->insts[i].op == OP_JMP) {
			prog->insts[i].x += delta;
		} else if (prog->insts[i].op == OP_SPLIT) {
			prog->insts[i].x += delta;
			prog->insts[i].y += delta;
		}
	}
}

/* 在 index 位置前插入 1 条指令，并同步修正 [index, ninst) 区间内的跳转目标。 */
static int prog_insert_at(struct re_prog *prog, int index, struct re_inst inst)
{
	if (prog_reserve(prog, 1) != REG_OK)
		return REG_ESPACE;
	if (index < prog->ninst) {
		memmove(&prog->insts[index + 1], &prog->insts[index],
			(size_t)(prog->ninst - index) * sizeof(*prog->insts));
		prog_shift_targets(prog, index + 1, prog->ninst + 1, 1);
	}
	prog->insts[index] = inst;
	prog->ninst++;
	return REG_OK;
}

/* 复制 [start, end) 片段到末尾，并重定位片段内部跳转目标。 */
static int prog_clone_fragment(struct re_prog *prog, int start, int end, int *out_start)
{
	int len = end - start;

	if (prog_reserve(prog, len) != REG_OK)
		return REG_ESPACE;
	int dst = prog->ninst;

	memcpy(&prog->insts[dst], &prog->insts[start], (size_t)len * sizeof(*prog->insts));
	prog->ninst += len;
	prog_shift_targets(prog, dst, prog->ninst, dst - start);
	if (out_start)
		*out_start = dst;
	return REG_OK;
}

static bool apply_posix_ctype(struct re_class *cls, const char *name, size_t len, bool icase)
{
	int (*fn)(int) = NULL;

	if (len == 5 && !memcmp(name, "alnum", 5))
		fn = isalnum;
	else if (len == 5 && !memcmp(name, "alpha", 5))
		fn = isalpha;
	else if (len == 5 && !memcmp(name, "blank", 5))
		fn = isblank;
	else if (len == 5 && !memcmp(name, "cntrl", 5))
		fn = iscntrl;
	else if (len == 5 && !memcmp(name, "digit", 5))
		fn = isdigit;
	else if (len == 5 && !memcmp(name, "graph", 5))
		fn = isgraph;
	else if (len == 5 && !memcmp(name, "lower", 5))
		fn = islower;
	else if (len == 5 && !memcmp(name, "print", 5))
		fn = isprint;
	else if (len == 5 && !memcmp(name, "punct", 5))
		fn = ispunct;
	else if (len == 5 && !memcmp(name, "space", 5))
		fn = isspace;
	else if (len == 5 && !memcmp(name, "upper", 5))
		fn = isupper;
	else if (len == 6 && !memcmp(name, "xdigit", 6))
		fn = isxdigit;
	else
		return false;

	for (int c = 0; c < 256; c++) {
		if (fn(c))
			class_set(cls, (unsigned char)c, icase);
	}
	return true;
}

static int parse_class(struct re_parser *ps)
{
	struct re_class cls;
	bool icase = (ps->prog->cflags & REG_ICASE) != 0;
	bool negate = false;

	memset(&cls, 0, sizeof(cls));
	if (*ps->p == '^') {
		negate = true;
		ps->p++;
	}

	bool first = true;

	while (*ps->p && (first || *ps->p != ']')) {
		first = false;
		if (ps->p[0] == '[' && ps->p[1] == ':') {
			const char *start = ps->p + 2;
			const char *end = strstr(start, ":]");

			if (!end)
				return REG_EBRACK;
			if (!apply_posix_ctype(&cls, start, (size_t)(end - start), icase))
				return REG_ECTYPE;
			ps->p = end + 2;
			continue;
		}
		unsigned char lo = (unsigned char)*ps->p++;

		if (ps->p[0] == '-' && ps->p[1] && ps->p[1] != ']') {
			ps->p++;
			unsigned char hi = (unsigned char)*ps->p++;

			if (lo > hi)
				return REG_ERANGE;
			for (unsigned int c = lo; c <= hi; c++)
				class_set(&cls, (unsigned char)c, icase);
		} else {
			class_set(&cls, lo, icase);
		}
	}
	if (*ps->p != ']')
		return REG_EBRACK;
	ps->p++;

	if (negate) {
		for (size_t i = 0; i < sizeof(cls.bits); i++)
			cls.bits[i] = (unsigned char)~cls.bits[i];
		cls.bits[0] &= (unsigned char)~1U; /* NUL 永不匹配 */
		if (ps->prog->cflags & REG_NEWLINE)
			cls.bits['\n' >> 3] &= (unsigned char)~(1U << ('\n' & 7));
	}

	int id = prog_add_class(ps->prog, &cls);

	if (id < 0)
		return REG_ESPACE;
	if (prog_emit(ps->prog, (struct re_inst){ .op = OP_CLASS, .x = id }) < 0)
		return REG_ESPACE;
	return REG_OK;
}

/* 解析 {m}, {m,}, {m,n}（ERE）或 \{m\}, \{m,\}, \{m,n\}（BRE）。 */
static int parse_bound(struct re_parser *ps, bool ere, int *out_min, int *out_max)
{
	if (!isdigit((unsigned char)*ps->p))
		return REG_BADBR;
	int lo = 0;

	while (isdigit((unsigned char)*ps->p)) {
		lo = lo * 10 + (*ps->p++ - '0');
		if (lo > RE_DUP_MAX)
			return REG_BADBR;
	}
	int hi = lo;

	if (*ps->p == ',') {
		ps->p++;
		if ((ere && *ps->p == '}') || (!ere && ps->p[0] == '\\' && ps->p[1] == '}')) {
			hi = -1;
		} else if (isdigit((unsigned char)*ps->p)) {
			hi = 0;
			while (isdigit((unsigned char)*ps->p)) {
				hi = hi * 10 + (*ps->p++ - '0');
				if (hi > RE_DUP_MAX)
					return REG_BADBR;
			}
			if (hi < lo)
				return REG_BADBR;
		} else {
			return REG_BADBR;
		}
	}
	if (ere) {
		if (*ps->p != '}')
			return REG_EBRACE;
		ps->p++;
	} else {
		if (ps->p[0] != '\\' || ps->p[1] != '}')
			return REG_EBRACE;
		ps->p += 2;
	}
	*out_min = lo;
	*out_max = hi;
	return REG_OK;
}

static int apply_bound(struct re_prog *prog, int atom_start, int atom_end, int lo, int hi)
{
	if (lo == 0 && hi == 0) {
		prog->ninst = atom_start;
		return REG_OK;
	}
	if (lo == 0 && hi == 1) {
		return prog_insert_at(prog, atom_start, (struct re_inst){
			.op = OP_SPLIT, .x = atom_start + 1, .y = atom_end + 1,
		});
	}
	if (lo == 0 && hi < 0) {
		int err = prog_insert_at(prog, atom_start, (struct re_inst){
			.op = OP_SPLIT, .x = atom_start + 1, .y = atom_end + 2,
		});

		if (err != REG_OK)
			return err;
		return prog_emit(prog, (struct re_inst){ .op = OP_JMP, .x = atom_start }) < 0
			? REG_ESPACE : REG_OK;
	}
	if (lo == 1 && hi < 0) {
		return prog_emit(prog, (struct re_inst){
			.op = OP_SPLIT, .x = atom_start, .y = atom_end + 1,
		}) < 0 ? REG_ESPACE : REG_OK;
	}

	/* 一般 {lo, hi}：先保留/克隆 lo 次必选，再追加 (hi - lo) 次可选或尾部 *。 */
	int last_start = atom_start;
	int copies = lo > 0 ? lo : 1;

	for (int i = 1; i < copies; i++) {
		int err = prog_clone_fragment(prog, atom_start, atom_end, &last_start);

		if (err != REG_OK)
			return err;
	}
	if (hi < 0) {
		return prog_emit(prog, (struct re_inst){
			.op = OP_SPLIT, .x = last_start, .y = prog->ninst + 1,
		}) < 0 ? REG_ESPACE : REG_OK;
	}
	int opt_count = hi - lo;
	int start_opt = lo == 0 ? 1 : 0;

	if (lo == 0) {
		int err = prog_insert_at(prog, atom_start, (struct re_inst){
			.op = OP_SPLIT, .x = atom_start + 1, .y = atom_end + 1,
		});

		if (err != REG_OK)
			return err;
		atom_start++;
		atom_end++;
	}
	for (int i = start_opt; i < opt_count; i++) {
		int frag_start;
		int err = prog_clone_fragment(prog, atom_start, atom_end, &frag_start);

		if (err != REG_OK)
			return err;
		err = prog_insert_at(prog, frag_start, (struct re_inst){
			.op = OP_SPLIT, .x = frag_start + 1, .y = prog->ninst + 1,
		});
		if (err != REG_OK)
			return err;
	}
	return REG_OK;
}

static int parse_alt(struct re_parser *ps);

static int parse_concat(struct re_parser *ps)
{
	bool ere = (ps->prog->cflags & REG_EXTENDED) != 0;
	int atom_idx = 0;

	while (*ps->p) {
		if (ere && (*ps->p == '|' || (*ps->p == ')' && ps->depth > 0)))
			break;
		if (!ere && ps->p[0] == '\\' && ps->p[1] == ')')
			break;

		int atom_start = ps->prog->ninst;
		bool repeatable = true;
		char c = *ps->p;

		if (c == '^' && (ere || atom_idx == 0)) {
			ps->p++;
			if (prog_emit(ps->prog, (struct re_inst){ .op = OP_BOL }) < 0)
				return REG_ESPACE;
			repeatable = false;
		} else if (c == '$' && (ere || !ps->p[1] || (ps->p[1] == '\\' && ps->p[2] == ')'))) {
			ps->p++;
			if (prog_emit(ps->prog, (struct re_inst){ .op = OP_EOL }) < 0)
				return REG_ESPACE;
			repeatable = false;
		} else if (c == '.') {
			ps->p++;
			if (prog_emit(ps->prog, (struct re_inst){ .op = OP_ANY }) < 0)
				return REG_ESPACE;
		} else if (c == '[') {
			ps->p++;
			int err = parse_class(ps);

			if (err != REG_OK)
				return err;
		} else if (ere && c == '(') {
			if (ps->depth >= RE_MAX_DEPTH)
				return REG_ESPACE;
			ps->p++;
			size_t grp = ++ps->prog->nsub;

			if (grp < RE_MAX_GROUPS &&
			    prog_emit(ps->prog, (struct re_inst){
				.op = OP_SAVE, .slot = (unsigned short)(grp * 2),
			    }) < 0)
				return REG_ESPACE;
			ps->depth++;
			int err = parse_alt(ps);
			ps->depth--;
			if (err != REG_OK)
				return err;
			if (*ps->p != ')')
				return REG_EPAREN;
			ps->p++;
			if (grp < RE_MAX_GROUPS &&
			    prog_emit(ps->prog, (struct re_inst){
				.op = OP_SAVE, .slot = (unsigned short)(grp * 2 + 1),
			    }) < 0)
				return REG_ESPACE;
		} else if (!ere && c == '\\' && ps->p[1] == '(') {
			if (ps->depth >= RE_MAX_DEPTH)
				return REG_ESPACE;
			ps->p += 2;
			size_t grp = ++ps->prog->nsub;

			if (grp < RE_MAX_GROUPS &&
			    prog_emit(ps->prog, (struct re_inst){
				.op = OP_SAVE, .slot = (unsigned short)(grp * 2),
			    }) < 0)
				return REG_ESPACE;
			ps->depth++;
			int err = parse_alt(ps);
			ps->depth--;
			if (err != REG_OK)
				return err;
			if (ps->p[0] != '\\' || ps->p[1] != ')')
				return REG_EPAREN;
			ps->p += 2;
			if (grp < RE_MAX_GROUPS &&
			    prog_emit(ps->prog, (struct re_inst){
				.op = OP_SAVE, .slot = (unsigned short)(grp * 2 + 1),
			    }) < 0)
				return REG_ESPACE;
		} else if (c == '\\') {
			ps->p++;
			if (!*ps->p)
				return REG_EESCAPE;
			if (!ere && *ps->p == '{')
				return REG_BADRPT;
			unsigned char lit = (unsigned char)*ps->p++;

			if (ps->prog->cflags & REG_ICASE)
				lit = (unsigned char)tolower(lit);
			if (prog_emit(ps->prog, (struct re_inst){ .op = OP_CHAR, .ch = lit }) < 0)
				return REG_ESPACE;
		} else if (ere && (c == '*' || c == '+' || c == '?' || c == '{')) {
			return REG_BADRPT;
		} else if (!ere && c == '*' && atom_idx > 0) {
			/* BRE 开头或 \( 后的 * 按字面量处理，其余孤立 * 非法。 */
			return REG_BADRPT;
		} else {
			unsigned char lit = (unsigned char)*ps->p++;

			if (ps->prog->cflags & REG_ICASE)
				lit = (unsigned char)tolower(lit);
			if (prog_emit(ps->prog, (struct re_inst){ .op = OP_CHAR, .ch = lit }) < 0)
				return REG_ESPACE;
		}

		atom_idx++;

		/* 解析紧随原子的量词。 */
		int lo = 1, hi = 1;
		bool has_quant = false;

		if (*ps->p == '*') {
			if (!ere && !repeatable) {
				/* BRE 中 ^* 的 * 是字面量，留给下一轮循环消费。 */
			} else {
				ps->p++;
				lo = 0;
				hi = -1;
				has_quant = true;
			}
		} else if (ere && *ps->p == '+') {
			ps->p++;
			lo = 1;
			hi = -1;
			has_quant = true;
		} else if (ere && *ps->p == '?') {
			ps->p++;
			lo = 0;
			hi = 1;
			has_quant = true;
		} else if (ere && *ps->p == '{') {
			ps->p++;
			int err = parse_bound(ps, true, &lo, &hi);

			if (err != REG_OK)
				return err;
			has_quant = true;
		} else if (!ere && ps->p[0] == '\\' && ps->p[1] == '{') {
			ps->p += 2;
			int err = parse_bound(ps, false, &lo, &hi);

			if (err != REG_OK)
				return err;
			has_quant = true;
		}

		if (has_quant) {
			if (!repeatable)
				return REG_BADRPT;
			int err = apply_bound(ps->prog, atom_start, ps->prog->ninst, lo, hi);

			if (err != REG_OK)
				return err;
			if (ere && (*ps->p == '*' || *ps->p == '+' || *ps->p == '?' || *ps->p == '{'))
				return REG_BADRPT;
		}
	}
	return REG_OK;
}

static int parse_alt(struct re_parser *ps)
{
	bool ere = (ps->prog->cflags & REG_EXTENDED) != 0;
	int left_start = ps->prog->ninst;
	int err = parse_concat(ps);

	if (err != REG_OK)
		return err;
	if (!ere || *ps->p != '|')
		return REG_OK;

	/* 递归展开 A|B|C -> SPLIT(A, B|C); A; JMP(end); B|C */
	ps->p++;
	err = prog_insert_at(ps->prog, left_start, (struct re_inst){
		.op = OP_SPLIT, .x = left_start + 1, .y = 0,
	});
	if (err != REG_OK)
		return err;
	int jmp_pc = prog_emit(ps->prog, (struct re_inst){ .op = OP_JMP, .x = 0 });

	if (jmp_pc < 0)
		return REG_ESPACE;
	ps->prog->insts[left_start].y = ps->prog->ninst;
	err = parse_alt(ps);
	if (err != REG_OK)
		return err;
	ps->prog->insts[jmp_pc].x = ps->prog->ninst;
	return REG_OK;
}

int regcomp(regex_t *preg, const char *pattern, int cflags)
{
	if (!preg || !pattern)
		return REG_BADPAT;

	struct re_prog *prog = calloc(1, sizeof(*prog));

	if (!prog)
		return REG_ESPACE;
	prog->cflags = cflags;

	if (prog_emit(prog, (struct re_inst){ .op = OP_SAVE, .slot = 0 }) < 0) {
		free(prog->insts);
		free(prog);
		return REG_ESPACE;
	}

	struct re_parser ps = { .p = pattern, .prog = prog };
	int err = parse_alt(&ps);

	if (err == REG_OK && *ps.p != '\0') {
		if (!(cflags & REG_EXTENDED) && ps.p[0] == '\\' && ps.p[1] == ')')
			err = REG_EPAREN;
		else
			err = REG_BADPAT;
	}
	if (err == REG_OK) {
		if (prog_emit(prog, (struct re_inst){ .op = OP_SAVE, .slot = 1 }) < 0 ||
		    prog_emit(prog, (struct re_inst){ .op = OP_MATCH }) < 0)
			err = REG_ESPACE;
	}
	if (err != REG_OK) {
		free(prog->insts);
		free(prog->classes);
		free(prog);
		preg->__impl = NULL;
		preg->re_nsub = 0;
		return err;
	}

	preg->__impl = prog;
	preg->re_nsub = (cflags & REG_NOSUB) ? 0 : prog->nsub;
	return REG_OK;
}

struct re_thread {
	int pc;
	regoff_t saved[RE_MAX_SLOTS];
};

struct re_list {
	struct re_thread *items;
	int count;
};

static bool bol_ok(const char *s, size_t pos, int cflags, int eflags)
{
	if (pos == 0)
		return (eflags & REG_NOTBOL) == 0;
	return (cflags & REG_NEWLINE) && s[pos - 1] == '\n';
}

static bool eol_ok(const char *s, size_t pos, size_t len, int cflags, int eflags)
{
	if (pos == len)
		return (eflags & REG_NOTEOL) == 0;
	return (cflags & REG_NEWLINE) && s[pos] == '\n';
}

static void add_thread(const struct re_prog *prog, struct re_list *list,
		       unsigned int *visited, unsigned int gen,
		       int pc, const regoff_t saved[RE_MAX_SLOTS],
		       const char *s, size_t pos, size_t len, int eflags)
{
	/* 显式小栈展开 epsilon 闭包，避免深层递归。 */
	struct re_thread local_stack[16];
	struct re_thread *st = local_stack;
	int st_cap = 16;
	int sp = 0;

	st[sp].pc = pc;
	memcpy(st[sp].saved, saved, sizeof(st[sp].saved));
	sp++;

	while (sp > 0) {
		sp--;
		int cur = st[sp].pc;
		regoff_t cur_saved[RE_MAX_SLOTS];

		memcpy(cur_saved, st[sp].saved, sizeof(cur_saved));
		if (visited[cur] == gen)
			continue;
		visited[cur] = gen;

		const struct re_inst *in = &prog->insts[cur];

		switch (in->op) {
		case OP_JMP:
			st[sp].pc = in->x;
			memcpy(st[sp].saved, cur_saved, sizeof(cur_saved));
			sp++;
			break;
		case OP_SPLIT:
			if (sp + 2 > st_cap) {
				int ncap = st_cap * 2;
				struct re_thread *nst = malloc((size_t)ncap * sizeof(*nst));

				if (!nst)
					goto out;
				memcpy(nst, st, (size_t)sp * sizeof(*nst));
				if (st != local_stack)
					free(st);
				st = nst;
				st_cap = ncap;
			}
			/* 先压入低优先级 y，再压入高优先级 x，使 x 先出栈。 */
			st[sp].pc = in->y;
			memcpy(st[sp].saved, cur_saved, sizeof(cur_saved));
			sp++;
			st[sp].pc = in->x;
			memcpy(st[sp].saved, cur_saved, sizeof(cur_saved));
			sp++;
			break;
		case OP_SAVE:
			if (in->slot < RE_MAX_SLOTS)
				cur_saved[in->slot] = (regoff_t)pos;
			st[sp].pc = cur + 1;
			memcpy(st[sp].saved, cur_saved, sizeof(cur_saved));
			sp++;
			break;
		case OP_BOL:
			if (bol_ok(s, pos, prog->cflags, eflags)) {
				st[sp].pc = cur + 1;
				memcpy(st[sp].saved, cur_saved, sizeof(cur_saved));
				sp++;
			}
			break;
		case OP_EOL:
			if (eol_ok(s, pos, len, prog->cflags, eflags)) {
				st[sp].pc = cur + 1;
				memcpy(st[sp].saved, cur_saved, sizeof(cur_saved));
				sp++;
			}
			break;
		default:
			list->items[list->count].pc = cur;
			memcpy(list->items[list->count].saved, cur_saved, sizeof(cur_saved));
			list->count++;
			break;
		}
	}

out:
	if (st != local_stack)
		free(st);
}

int regexec(const regex_t *preg, const char *string, size_t nmatch,
	    regmatch_t pmatch[], int eflags)
{
	if (!preg || !preg->__impl || !string)
		return REG_NOMATCH;

	const struct re_prog *prog = preg->__impl;
	int ninst = prog->ninst;
	size_t len = strlen(string);
	bool icase = (prog->cflags & REG_ICASE) != 0;
	bool newline = (prog->cflags & REG_NEWLINE) != 0;

	struct re_thread *buf_a = malloc((size_t)ninst * sizeof(*buf_a));
	struct re_thread *buf_b = malloc((size_t)ninst * sizeof(*buf_b));
	unsigned int *visited = calloc((size_t)ninst, sizeof(*visited));

	if (!buf_a || !buf_b || !visited) {
		free(buf_a);
		free(buf_b);
		free(visited);
		return REG_ESPACE;
	}

	struct re_list cur = { .items = buf_a, .count = 0 };
	struct re_list nxt = { .items = buf_b, .count = 0 };
	unsigned int gen = 1;
	bool matched = false;
	regoff_t best[RE_MAX_SLOTS];
	regoff_t init_saved[RE_MAX_SLOTS];

	for (int i = 0; i < RE_MAX_SLOTS; i++) {
		best[i] = -1;
		init_saved[i] = -1;
	}

	for (size_t pos = 0; pos <= len; pos++) {
		if (!matched) {
			/* 尚未命中时，在每个位置尝试启动一条新匹配线程。 */
			add_thread(prog, &cur, visited, gen, 0, init_saved,
				   string, pos, len, eflags);
		}
		gen++;
		if (cur.count == 0) {
			if (matched)
				break;
			continue;
		}

		nxt.count = 0;
		unsigned char ch = pos < len ? (unsigned char)string[pos] : 0;
		unsigned char cmp_ch = icase ? (unsigned char)tolower(ch) : ch;

		for (int i = 0; i < cur.count; i++) {
			const struct re_thread *th = &cur.items[i];
			const struct re_inst *in = &prog->insts[th->pc];

			/* 已有更靠左的匹配时，忽略起点更靠右的线程。 */
			if (matched && th->saved[0] > best[0])
				continue;

			if (in->op == OP_MATCH) {
				if (!matched || th->saved[0] < best[0] ||
				    (th->saved[0] == best[0] && th->saved[1] > best[1])) {
					matched = true;
					memcpy(best, th->saved, sizeof(best));
				}
				continue;
			}
			if (pos == len)
				continue;

			bool ok = false;

			if (in->op == OP_CHAR)
				ok = cmp_ch == in->ch;
			else if (in->op == OP_ANY)
				ok = !newline || ch != '\n';
			else if (in->op == OP_CLASS)
				ok = class_test(&prog->classes[in->x], ch);

			if (ok) {
				add_thread(prog, &nxt, visited, gen, th->pc + 1, th->saved,
					   string, pos + 1, len, eflags);
			}
		}

		struct re_list tmp = cur;

		cur = nxt;
		nxt = tmp;
	}

	free(buf_a);
	free(buf_b);
	free(visited);

	if (!matched)
		return REG_NOMATCH;

	if (!(prog->cflags & REG_NOSUB) && pmatch && nmatch > 0) {
		for (size_t i = 0; i < nmatch; i++) {
			if (i < RE_MAX_GROUPS) {
				pmatch[i].rm_so = best[i * 2];
				pmatch[i].rm_eo = best[i * 2 + 1];
			} else {
				pmatch[i].rm_so = -1;
				pmatch[i].rm_eo = -1;
			}
		}
	}
	return REG_OK;
}

size_t regerror(int errcode, const regex_t *preg, char *errbuf, size_t errbuf_size)
{
	static const char *const messages[] = {
		[REG_OK]       = "Success",
		[REG_NOMATCH]  = "No match",
		[REG_BADPAT]   = "Invalid regular expression",
		[REG_ECOLLATE] = "Invalid collating element",
		[REG_ECTYPE]   = "Invalid character class name",
		[REG_EESCAPE]  = "Trailing backslash",
		[REG_ESUBREG]  = "Invalid back reference",
		[REG_EBRACK]   = "Unmatched '['",
		[REG_EPAREN]   = "Unmatched '(' or '\\('",
		[REG_EBRACE]   = "Unmatched '{' or '\\{'",
		[REG_BADBR]    = "Invalid content of '\\{\\}'",
		[REG_ERANGE]   = "Invalid range end",
		[REG_ESPACE]   = "Out of memory",
		[REG_BADRPT]   = "Invalid preceding regular expression",
	};
	const char *msg = "Unknown regex error";

	(void)preg;
	if ((unsigned int)errcode < sizeof(messages) / sizeof(messages[0]) && messages[errcode])
		msg = messages[errcode];
	size_t need = strlen(msg) + 1;

	if (errbuf && errbuf_size > 0)
		strlcpy(errbuf, msg, errbuf_size);
	return need;
}

void regfree(regex_t *preg)
{
	if (!preg || !preg->__impl)
		return;
	struct re_prog *prog = preg->__impl;

	free(prog->insts);
	free(prog->classes);
	free(prog);
	preg->__impl = NULL;
	preg->re_nsub = 0;
}
