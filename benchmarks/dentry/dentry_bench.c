/*
 * 跨平台用户态 VFS dentry 基准测试（Minux / Linux / macOS）。
 * 使用固定种子的确定性生成器构造单份大规模无规律目录项数据集（兼具超万级单目录扇出、
 * 多层异构目录树、内联/堆分配变长文件名、公共前后缀干扰与乱序穿插创建），
 * 直接通过内核系统调用接口（openat / fstatat / mkdirat / unlinkat / renameat /
 * getdents64）及 /proc/meminfo 测量查找、创建、删除、重命名、遍历耗时与内存开销。
 */
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) && !defined(MINUX_USER_DIRENT_H)
#include <sys/syscall.h>
#endif

#define DATASET_SEED UINT64_C(0x44454e5452593236)

enum {
	FULL_BATCHES = 11,
	DEFAULT_DENTRIES = 65536,
	MIN_DENTRIES = 64,
	MAX_DENTRIES = 65536,
	INLINE_NAME_LIMIT = 32,
	MIN_NAME_LEN = 4,
	MAX_NAME_LEN = 52,
	MAX_TREE_DIR_NAME = 12,
	MAX_TREE_DEPTH = 4,
	MAX_REL_PATH = 112,
	LOOKUP_OPS = 2048,
	OPEN_OPS = 1024,
	MISS_OPS = 512,
	UPDATE_OPS = 256,
	READDIR_OPS = 4,
	CHURN_PERIOD = 64,
	CHURN_BURST = 8,
	CHURN_CAP = 256,
	SEEN_BITS = 18,
	SEEN_CAP = 1U << SEEN_BITS,
};

enum parent_root {
	PARENT_FLAT = -1,
	PARENT_TREE = -2,
};

enum name_pattern {
	PAT_SHARED_PREFIX,
	PAT_SHARED_SUFFIX,
	PAT_DOTFILE,
	PAT_SEGMENTED,
	PAT_TOKEN,
	PAT_COUNT
};

enum workload {
	LOOKUP_FLAT,
	LOOKUP_TREE,
	OPEN_CLOSE,
	LOOKUP_MISS,
	CREATE,
	UNLINK,
	RENAME,
	READDIR,
	CASES
};

enum driver {
	DRV_LOOKUP_FLAT,
	DRV_LOOKUP_TREE,
	DRV_OPEN_CLOSE,
	DRV_LOOKUP_MISS,
	DRV_CREATE_UNLINK,
	DRV_RENAME,
	DRV_READDIR,
	DRIVERS
};

struct dentry_item {
	char name[56];
	int32_t parent_idx; /* PARENT_FLAT、PARENT_TREE，或 dataset[] 中父目录下标 */
	uint8_t namelen;
	uint8_t depth;      /* 相对 flat/ 或 tree/ 的深度（1 ~ 4） */
	uint8_t is_dir;
	uint8_t pattern;
};

struct seen_slot {
	const char *name;
	int32_t parent;
	uint8_t len;
	uint8_t used;
};

struct mem_snapshot {
	int valid;
	unsigned long long total_kb;
	unsigned long long free_kb;
};

static const char names[CASES][16] = {
	"lookup_flat", "lookup_tree", "open_close", "lookup_miss",
	"create", "unlink", "rename", "readdir"
};

static const char pattern_labels[PAT_COUNT][16] = {
	"shared_prefix", "shared_suffix", "dotfile", "segmented", "token"
};

static const char *const shared_prefixes[8] = {
	"vfs_dentry_cache_",
	"common_module_hdr_",
	"pkg_core_service_",
	"drv_virtio_queue_",
	"mm_slab_page_obj_",
	"net_ipv4_skbuff_",
	"ext2_inode_block_",
	"proc_task_status_",
};

static const char *const shared_suffixes[8] = {
	"_state.json",
	"_config.toml",
	".module.ko",
	"_metrics.log",
	"_entry.bin",
	".schema.h",
	"_table.dat",
	".target.elf",
};

/* 全程使用静态数组并在采样前预触达，避免运行期 malloc 或用户态缺页污染内存测量。 */
static struct dentry_item dataset[MAX_DENTRIES];
static uint32_t insert_order[MAX_DENTRIES];
static uint32_t flat_all[MAX_DENTRIES];
static uint32_t flat_files[MAX_DENTRIES];
static uint32_t tree_all[MAX_DENTRIES];
static uint32_t tree_dirs[MAX_DENTRIES];
static uint32_t dir_weights[MAX_DENTRIES];
static uint32_t dir_fanout[MAX_DENTRIES];
static int32_t first_child[MAX_DENTRIES];
static int32_t next_sibling[MAX_DENTRIES];
static uint32_t ready_queue[MAX_DENTRIES];
static struct seen_slot seen_table[SEEN_CAP];

static uint32_t num_flat_all;
static uint32_t num_flat_files;
static uint32_t num_tree_all;
static uint32_t num_tree_dirs;
static uint32_t num_heap_names;

static char miss_names[MISS_OPS][56];
static char create_names[UPDATE_OPS][56];
static char rename_names[UPDATE_OPS][56];
static char churn_names[CHURN_CAP][56];
static uint8_t churn_live[CHURN_CAP];

static long long elapsed[CASES][FULL_BATCHES + 1];
static uint32_t chosen[LOOKUP_OPS];
static uint32_t perm_idx[LOOKUP_OPS];
static const char *name_queries[LOOKUP_OPS];
static uint8_t want_dir[LOOKUP_OPS];
static char tree_queries[LOOKUP_OPS][MAX_REL_PATH];
static int op_results[LOOKUP_OPS];
static int op_errnos[LOOKUP_OPS];
static struct stat stat_bufs[4];
static unsigned char dirent_buf[32768] __attribute__((aligned(8)));

static void fail(const char *op)
{
	perror(op);
	exit(EXIT_FAILURE);
}

static void fail_msg(const char *msg)
{
	fprintf(stderr, "dentry_bench: %s\n", msg);
	exit(EXIT_FAILURE);
}

static long long now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		fail("clock_gettime");
	return (long long)ts.tv_sec * 1000000000LL + (long long)ts.tv_nsec;
}

static unsigned int workload_ops(enum workload w)
{
	switch (w) {
	case LOOKUP_FLAT:
	case LOOKUP_TREE:
		return LOOKUP_OPS;
	case OPEN_CLOSE:
		return OPEN_OPS;
	case LOOKUP_MISS:
		return MISS_OPS;
	case CREATE:
	case UNLINK:
	case RENAME:
		return UPDATE_OPS;
	case READDIR:
		return READDIR_OPS;
	default:
		return 1;
	}
}

static int compare_ll(const void *a, const void *b)
{
	long long x = *(const long long *)a;
	long long y = *(const long long *)b;

	return (x > y) - (x < y);
}

static int compare_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a;
	uint32_t y = *(const uint32_t *)b;

	return (x > y) - (x < y);
}

/* SplitMix64：跨平台位级确定性伪随机数，保证 Minux / Linux / macOS 数据集完全一致。 */
static uint64_t next_rand64(uint64_t *state)
{
	uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));

	z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

/*
 * 仅使用小写字母与数字（36 字符集），确保在大小写敏感（Minux / Linux）
 * 与默认大小写不敏感（macOS APFS）文件系统上具有完全一致的唯一性语义。
 */
static char rand_alnum(uint64_t *rng)
{
	static const char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz";

	return alphabet[next_rand64(rng) % 36];
}

static char rand_alpha(uint64_t *rng)
{
	return (char)('a' + (next_rand64(rng) % 26));
}

/*
 * 异构文件名长度分布（4 ~ 52 字节）：
 * 约 75% 落在 < 32 字节（命中 dentry->iname 内联存储，含紧贴 31 字节上沿），
 * 约 25% 落在 >= 32 字节（触发内核 kmalloc 外部长名分配）。
 */
static uint8_t pick_name_len(uint64_t *rng, int force_bucket)
{
	uint64_t r = force_bucket >= 0 ? (uint64_t)force_bucket : (next_rand64(rng) % 100);

	if (r < 15)
		return (uint8_t)(4U + (next_rand64(rng) % 5));   /* [4..8]   */
	if (r < 50)
		return (uint8_t)(9U + (next_rand64(rng) % 11));  /* [9..19]  */
	if (r < 75)
		return (uint8_t)(20U + (next_rand64(rng) % 12)); /* [20..31] */
	if (r < 90)
		return (uint8_t)(32U + (next_rand64(rng) % 10)); /* [32..41] */
	return (uint8_t)(42U + (next_rand64(rng) % 11));         /* [42..52] */
}

static uint8_t build_irregular_name(uint64_t *rng, uint8_t len, enum name_pattern pat,
				    char out[56])
{
	if (len < MIN_NAME_LEN || len > MAX_NAME_LEN)
		fail_msg("invalid target name length");

	size_t pos = 0;

	switch (pat) {
	case PAT_SHARED_PREFIX: {
		const char *pfx = shared_prefixes[next_rand64(rng) & 7U];
		size_t plen = strlen(pfx);

		/* 至少保留末尾 5 个随机字符以确保大目录内无碰撞空间充足。 */
		if (plen + 5 > len)
			plen = len > 5 ? (size_t)(len - 5) : 0;
		if (plen > 0) {
			memcpy(out, pfx, plen);
			pos = plen;
		}
		while (pos < len)
			out[pos++] = rand_alnum(rng);
		break;
	}
	case PAT_SHARED_SUFFIX: {
		const char *sfx = shared_suffixes[next_rand64(rng) & 7U];
		size_t slen = strlen(sfx);

		if (slen + 5 > len)
			slen = 0;
		size_t stem = len - slen;

		out[pos++] = rand_alpha(rng);
		for (; pos < stem; pos++)
			out[pos] = (pos % 6 == 3) ? '_' : rand_alnum(rng);
		if (slen > 0) {
			memcpy(out + pos, sfx, slen);
			pos += slen;
		}
		break;
	}
	case PAT_DOTFILE:
		out[pos++] = '.';
		out[pos++] = rand_alpha(rng);
		for (; pos < len; pos++)
			out[pos] = (pos % 7 == 4 && pos + 1 < len) ? '-' : rand_alnum(rng);
		break;
	case PAT_SEGMENTED: {
		static const char *const exts[5] = { ".c", ".h", ".o", ".ko", ".sh" };
		const char *ext = exts[next_rand64(rng) % 5];
		size_t elen = (len >= 9 && (next_rand64(rng) & 1U)) ? strlen(ext) : 0;
		size_t body = len - elen;
		size_t next_sep = 2 + (size_t)(next_rand64(rng) % 4);

		out[pos++] = rand_alpha(rng);
		while (pos < body) {
			if (pos == next_sep && pos + 1 < body) {
				out[pos++] = (next_rand64(rng) & 1U) ? '_' : '-';
				next_sep = pos + 3 + (size_t)(next_rand64(rng) % 5);
			} else {
				out[pos++] = rand_alnum(rng);
			}
		}
		if (elen > 0) {
			memcpy(out + pos, ext, elen);
			pos += elen;
		}
		break;
	}
	case PAT_TOKEN:
	default:
		while (pos < len)
			out[pos++] = rand_alnum(rng);
		break;
	}
	out[len] = '\0';
	return len;
}

static uint64_t hash_parent_name(int32_t parent, const char *name, uint8_t len)
{
	uint64_t h = UINT64_C(0xcbf29ce484222325) ^ (uint64_t)(uint32_t)parent;

	for (uint8_t i = 0; i < len; i++) {
		h ^= (unsigned char)name[i];
		h *= UINT64_C(0x100000001b3);
	}
	return h;
}

static int seen_insert(int32_t parent, const char *name, uint8_t len)
{
	uint32_t mask = SEEN_CAP - 1;
	uint32_t slot = (uint32_t)(hash_parent_name(parent, name, len) & mask);

	for (uint32_t step = 0; step < SEEN_CAP; step++) {
		struct seen_slot *s = &seen_table[(slot + step) & mask];

		if (!s->used) {
			s->used = 1;
			s->parent = parent;
			s->len = len;
			s->name = name;
			return 1;
		}
		if (s->parent == parent && s->len == len && memcmp(s->name, name, len) == 0)
			return 0;
	}
	fail_msg("uniqueness hash table exhausted");
	return 0;
}

static void generate_unique_name(uint64_t *rng, int32_t parent, int tree_dir,
				 int force_bucket, char out[56],
				 uint8_t *out_len, uint8_t *out_pat)
{
	for (unsigned int tries = 0; tries < 4096; tries++) {
		uint8_t len;
		enum name_pattern pat;

		if (tree_dir) {
			len = (uint8_t)(4U + (next_rand64(rng) % (MAX_TREE_DIR_NAME - 3)));
			pat = (next_rand64(rng) & 1U) ? PAT_SEGMENTED : PAT_TOKEN;
		} else {
			len = pick_name_len(rng, force_bucket);
			pat = (enum name_pattern)(next_rand64(rng) % PAT_COUNT);
		}
		build_irregular_name(rng, len, pat, out);
		if (seen_insert(parent, out, len)) {
			if (out_len)
				*out_len = len;
			if (out_pat)
				*out_pat = (uint8_t)pat;
			return;
		}
	}
	fail_msg("failed to synthesize unique entry name");
}

/* 构造相对 arena 根目录的路径（如 "flat/<name>" 或 "tree/d1/d2/<name>"）。 */
static size_t format_rel_path(uint32_t idx, char out[MAX_REL_PATH])
{
	uint32_t chain[MAX_TREE_DEPTH + 1];
	unsigned int depth = 0;
	int32_t cur = (int32_t)idx;

	while (cur >= 0) {
		if (depth > MAX_TREE_DEPTH)
			fail_msg("directory depth exceeded MAX_TREE_DEPTH");
		chain[depth++] = (uint32_t)cur;
		cur = dataset[cur].parent_idx;
	}
	const char *root = (cur == PARENT_FLAT) ? "flat" : "tree";
	size_t pos = strlen(root);

	memcpy(out, root, pos);
	for (unsigned int k = depth; k > 0; k--) {
		const struct dentry_item *it = &dataset[chain[k - 1]];

		if (pos + 1 + it->namelen >= MAX_REL_PATH)
			fail_msg("relative path overflow");
		out[pos++] = '/';
		memcpy(out + pos, it->name, it->namelen);
		pos += it->namelen;
	}
	out[pos] = '\0';
	return pos;
}

/* 长尾目录扇出权重：模拟大量中小型子目录夹杂少数高热度子目录的真实分布。 */
static uint32_t pick_dir_weight(uint64_t *rng)
{
	uint64_t r = next_rand64(rng) % 100;

	if (r < 50)
		return 1U + (uint32_t)(next_rand64(rng) % 2);
	if (r < 80)
		return 4U + (uint32_t)(next_rand64(rng) % 5);
	if (r < 95)
		return 12U + (uint32_t)(next_rand64(rng) % 12);
	return 36U + (uint32_t)(next_rand64(rng) % 29);
}

static void generate_dataset(unsigned int n)
{
	uint64_t rng = DATASET_SEED ^ ((uint64_t)n << 32);

	memset(seen_table, 0, sizeof(seen_table));
	memset(dir_fanout, 0, n * sizeof(dir_fanout[0]));
	num_flat_all = 0;
	num_flat_files = 0;
	num_tree_all = 0;
	num_tree_dirs = 0;
	num_heap_names = 0;

	unsigned int flat_target = (n * 3U) / 4U;
	unsigned int tree_target = n - flat_target;
	unsigned int dir_target = tree_target / 16U;

	if (dir_target < 4)
		dir_target = 4;
	if (dir_target > tree_target / 2U)
		dir_target = tree_target / 2U;

	/* 1. 构造高扇出单目录 flat/（默认 12,288 项：约 90% 普通文件 + 10% 空子目录）。 */
	for (unsigned int i = 0; i < flat_target; i++) {
		struct dentry_item *it = &dataset[i];

		it->parent_idx = PARENT_FLAT;
		it->depth = 1;
		it->is_dir = (next_rand64(&rng) % 10 == 0) ? 1 : 0;
		generate_unique_name(&rng, PARENT_FLAT, 0, -1,
				     it->name, &it->namelen, &it->pattern);
		if (it->namelen >= INLINE_NAME_LIMIT)
			num_heap_names++;
		flat_all[num_flat_all++] = i;
		if (!it->is_dir)
			flat_files[num_flat_files++] = i;
	}
	if (num_flat_files == 0)
		fail_msg("flat directory lacks regular files");

	/* 2. 构造多层异构目录树 tree/ 的目录骨架（深度 1 ~ 3，使叶文件达深度 2 ~ 4）。 */
	unsigned int top_dirs = dir_target / 6U;

	if (top_dirs < 2)
		top_dirs = 2;
	if (top_dirs > dir_target)
		top_dirs = dir_target;

	uint32_t weight_sum = 0;

	for (unsigned int d = 0; d < dir_target; d++) {
		unsigned int idx = flat_target + d;
		struct dentry_item *it = &dataset[idx];

		if (d < top_dirs) {
			it->parent_idx = PARENT_TREE;
			it->depth = 1;
		} else {
			/* 从已生成的深度 < 3 的目录中随机挂载子目录。 */
			uint32_t p_idx = tree_dirs[next_rand64(&rng) % d];

			while (dataset[p_idx].depth >= MAX_TREE_DEPTH - 1)
				p_idx = tree_dirs[next_rand64(&rng) % d];
			it->parent_idx = (int32_t)p_idx;
			it->depth = (uint8_t)(dataset[p_idx].depth + 1);
			dir_fanout[p_idx]++;
		}
		it->is_dir = 1;
		generate_unique_name(&rng, it->parent_idx, 1, -1,
				     it->name, &it->namelen, &it->pattern);
		tree_dirs[num_tree_dirs++] = idx;
		tree_all[num_tree_all++] = idx;
		weight_sum += pick_dir_weight(&rng);
		dir_weights[d] = weight_sum;
	}

	/* 3. 按长尾权重将叶文件分布到 tree/ 各层子目录中。 */
	for (unsigned int i = flat_target + dir_target; i < n; i++) {
		struct dentry_item *it = &dataset[i];
		uint32_t target_w = (uint32_t)(next_rand64(&rng) % weight_sum);
		unsigned int lo = 0, hi = dir_target - 1;

		while (lo < hi) {
			unsigned int mid = lo + (hi - lo) / 2;

			if (target_w < dir_weights[mid])
				hi = mid;
			else
				lo = mid + 1;
		}
		uint32_t p_idx = tree_dirs[lo];

		it->parent_idx = (int32_t)p_idx;
		it->depth = (uint8_t)(dataset[p_idx].depth + 1);
		it->is_dir = 0;
		generate_unique_name(&rng, it->parent_idx, 0, -1,
				     it->name, &it->namelen, &it->pattern);
		if (it->namelen >= INLINE_NAME_LIMIT)
			num_heap_names++;
		dir_fanout[p_idx]++;
		tree_all[num_tree_all++] = i;
	}

	/* 4. 预生成与 flat/ 严格无交集的负查找名、新建名与重命名目标名（覆盖短名与长名）。 */
	for (unsigned int i = 0; i < MISS_OPS; i++)
		generate_unique_name(&rng, PARENT_FLAT, 0, -1, miss_names[i], NULL, NULL);
	for (unsigned int i = 0; i < UPDATE_OPS; i++)
		generate_unique_name(&rng, PARENT_FLAT, 0, -1, create_names[i], NULL, NULL);
	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		/* 交替生成 < 32 B 内联名与 >= 32 B 长名，迫使 rename 频繁跨越内联/堆边界。 */
		int bucket = (i & 1U) ? 80 : 30;

		generate_unique_name(&rng, PARENT_FLAT, 0, bucket, rename_names[i], NULL, NULL);
	}
	for (unsigned int i = 0; i < CHURN_CAP; i++) {
		int bucket = (i & 1U) ? 82 : 25;

		generate_unique_name(&rng, PARENT_TREE, 0, bucket, churn_names[i], NULL, NULL);
	}

	/*
	 * 5. 随机拓扑打乱（Kahn 随机就绪池）：在严格满足“父目录先于子项”的前提下，
	 * 将 flat/ 与 tree/ 全部条目均匀随机穿插，打破按目录聚簇的物理 slab 连续性。
	 */
	for (unsigned int i = 0; i < n; i++) {
		first_child[i] = -1;
		next_sibling[i] = -1;
	}
	uint32_t ready_len = 0;

	for (unsigned int i = 0; i < n; i++) {
		int32_t p = dataset[i].parent_idx;

		if (p < 0) {
			ready_queue[ready_len++] = i;
		} else {
			next_sibling[i] = first_child[p];
			first_child[p] = (int32_t)i;
		}
	}
	for (unsigned int k = 0; k < n; k++) {
		if (ready_len == 0)
			fail_msg("cycle detected in directory topology");
		uint32_t pick = (uint32_t)(next_rand64(&rng) % ready_len);
		uint32_t u = ready_queue[pick];

		ready_queue[pick] = ready_queue[--ready_len];
		insert_order[k] = u;
		for (int32_t c = first_child[u]; c >= 0; c = next_sibling[c])
			ready_queue[ready_len++] = (uint32_t)c;
	}

	/* 自检相对路径长度严格受控，适配 Minux VFS_PATH_MAX = 128。 */
	static uint8_t seen_pos[MAX_DENTRIES];

	memset(seen_pos, 0, n);
	for (unsigned int k = 0; k < n; k++) {
		uint32_t u = insert_order[k];
		char rel[MAX_REL_PATH];
		size_t rlen = format_rel_path(u, rel);

		if (rlen + 24 >= 127)
			fail_msg("path exceeds Minux VFS_PATH_MAX budget");
		if (dataset[u].parent_idx >= 0 && !seen_pos[dataset[u].parent_idx])
			fail_msg("child scheduled ahead of parent directory");
		seen_pos[u] = 1;
	}
}

static void dump_dataset_summary(unsigned int n)
{
	static uint32_t tmp[MAX_DENTRIES];
	unsigned int len_buckets[5] = { 0 };
	unsigned int pat_buckets[PAT_COUNT] = { 0 };
	unsigned int depth_buckets[MAX_TREE_DEPTH + 1] = { 0 };

	for (unsigned int i = 0; i < n; i++) {
		uint8_t l = dataset[i].namelen;

		if (l <= 8) len_buckets[0]++;
		else if (l <= 19) len_buckets[1]++;
		else if (l < INLINE_NAME_LIMIT) len_buckets[2]++;
		else if (l <= 41) len_buckets[3]++;
		else len_buckets[4]++;

		if (dataset[i].pattern < PAT_COUNT)
			pat_buckets[dataset[i].pattern]++;
		if (dataset[i].depth <= MAX_TREE_DEPTH)
			depth_buckets[dataset[i].depth]++;
		tmp[i] = l;
	}
	qsort(tmp, n, sizeof(tmp[0]), compare_u32);

	printf("Dataset: dentries=%u seed=0x%016llx flat_entries=%u (files=%u, empty_dirs=%u) tree_entries=%u (dirs=%u, files=%u)\n",
	       n, (unsigned long long)DATASET_SEED,
	       num_flat_all, num_flat_files, num_flat_all - num_flat_files,
	       num_tree_all, num_tree_dirs, num_tree_all - num_tree_dirs);
	printf("Name len (bytes): min=%u p50=%u p95=%u max=%u | inline(<32)=%u heap(>=32)=%u\n",
	       tmp[0], tmp[n / 2], tmp[(n * 95) / 100], tmp[n - 1],
	       n - num_heap_names, num_heap_names);
	printf("Length buckets: [4..8]=%u [9..19]=%u [20..31]=%u [32..41]=%u [42..52]=%u\n",
	       len_buckets[0], len_buckets[1], len_buckets[2], len_buckets[3], len_buckets[4]);
	printf("Patterns: %s=%u %s=%u %s=%u %s=%u %s=%u\n",
	       pattern_labels[0], pat_buckets[0],
	       pattern_labels[1], pat_buckets[1],
	       pattern_labels[2], pat_buckets[2],
	       pattern_labels[3], pat_buckets[3],
	       pattern_labels[4], pat_buckets[4]);

	for (unsigned int d = 0; d < num_tree_dirs; d++)
		tmp[d] = dir_fanout[tree_dirs[d]];
	qsort(tmp, num_tree_dirs, sizeof(tmp[0]), compare_u32);
	printf("Tree depths: d1=%u d2=%u d3=%u d4=%u | tree dir fanout: min=%u p50=%u p95=%u max=%u\n",
	       depth_buckets[1] - num_flat_all, depth_buckets[2],
	       depth_buckets[3], depth_buckets[4],
	       tmp[0], tmp[num_tree_dirs / 2],
	       tmp[(num_tree_dirs * 95) / 100], tmp[num_tree_dirs - 1]);

	printf("First 12 shuffled insertions (order -> kind, depth, namelen, rel_path):\n");
	for (unsigned int k = 0; k < 12 && k < n; k++) {
		uint32_t u = insert_order[k];
		char rel[MAX_REL_PATH];

		format_rel_path(u, rel);
		printf("  #%2u idx=%5u %-4s depth=%u len=%2u %s\n",
		       k, u, dataset[u].is_dir ? "dir" : "file",
		       dataset[u].depth, dataset[u].namelen, rel);
	}
}

/* 预触达全部用户态静态工作区，防止构建目录树期间混入用户态按需缺页。 */
static void pretouch_buffers(void)
{
	memset(elapsed, 0, sizeof(elapsed));
	memset(chosen, 0, sizeof(chosen));
	memset(perm_idx, 0, sizeof(perm_idx));
	memset(name_queries, 0, sizeof(name_queries));
	memset(want_dir, 0, sizeof(want_dir));
	memset(tree_queries, 0, sizeof(tree_queries));
	memset(op_results, 0, sizeof(op_results));
	memset(op_errnos, 0, sizeof(op_errnos));
	memset(stat_bufs, 0, sizeof(stat_bufs));
	memset(dirent_buf, 0, sizeof(dirent_buf));
	memset(churn_live, 0, sizeof(churn_live));
}

/*
 * 直接通过 open/read/close 读取 /proc/meminfo（Minux 与 Linux 通用格式），
 * 不经过 fopen，避免触发任何堆内存分配；macOS 无 /proc 时自动跳过。
 */
static void sample_meminfo(struct mem_snapshot *out)
{
	char buf[512];
	int fd = open("/proc/meminfo", O_RDONLY);

	*out = (struct mem_snapshot){ 0 };
	if (fd < 0) {
		if (errno == ENOENT)
			return;
		fail("open /proc/meminfo");
	}
	ssize_t n = read(fd, buf, sizeof(buf) - 1);

	if (close(fd) < 0)
		fail("close /proc/meminfo");
	if (n <= 0)
		fail("read /proc/meminfo");
	buf[n] = '\0';

	int got_total = 0, got_free = 0;
	const char *p = buf;

	while (*p) {
		if (strncmp(p, "MemTotal:", 9) == 0) {
			out->total_kb = strtoull(p + 9, NULL, 10);
			got_total = 1;
		} else if (strncmp(p, "MemFree:", 8) == 0) {
			out->free_kb = strtoull(p + 8, NULL, 10);
			got_free = 1;
		}
		while (*p && *p != '\n')
			p++;
		if (*p == '\n')
			p++;
	}
	out->valid = (got_total && got_free && out->total_kb > 0);
}

static void create_empty_file_at(int dirfd, const char *path)
{
	int fd = openat(dirfd, path, O_CREAT | O_EXCL | O_RDWR, 0644);

	if (fd < 0)
		fail("openat create");
	if (close(fd) < 0)
		fail("close create");
}

/*
 * 按乱序 insert_order[] 构建完整目录项测试区，并穿插临时 churn 文件的创建与随机释放，
 * 在内核 128 B（dentry）与 64 B（长文件名）slab 页内制造真实的非连续空洞与乱序物理分布。
 */
static void build_arena(const char *arena_path, unsigned int n,
			int *out_arena_fd, int *out_flat_fd)
{
	uint64_t churn_rng = DATASET_SEED ^ UINT64_C(0x636875726e5f3236);
	uint32_t churn_cursor = 0;
	int arena_fd, flat_fd, churn_fd;

	if (mkdir(arena_path, 0755) < 0)
		fail("mkdir arena");
	arena_fd = open(arena_path, O_RDONLY | O_DIRECTORY);
	if (arena_fd < 0)
		fail("open arena");
	if (mkdirat(arena_fd, "flat", 0755) < 0 ||
	    mkdirat(arena_fd, "tree", 0755) < 0 ||
	    mkdirat(arena_fd, "churn", 0755) < 0)
		fail("mkdirat subroots");

	flat_fd = openat(arena_fd, "flat", O_RDONLY | O_DIRECTORY);
	churn_fd = openat(arena_fd, "churn", O_RDONLY | O_DIRECTORY);
	if (flat_fd < 0 || churn_fd < 0)
		fail("openat subroots");

	memset(churn_live, 0, sizeof(churn_live));
	for (unsigned int k = 0; k < n; k++) {
		if (k % CHURN_PERIOD == 0) {
			for (unsigned int b = 0; b < CHURN_BURST; b++) {
				uint32_t slot = (churn_cursor + b) % CHURN_CAP;

				if (!churn_live[slot]) {
					create_empty_file_at(churn_fd, churn_names[slot]);
					churn_live[slot] = 1;
				}
			}
			churn_cursor = (churn_cursor + CHURN_BURST) % CHURN_CAP;
			for (unsigned int b = 0; b < CHURN_BURST / 2; b++) {
				uint32_t slot = (uint32_t)(next_rand64(&churn_rng) % CHURN_CAP);

				if (churn_live[slot]) {
					if (unlinkat(churn_fd, churn_names[slot], 0) < 0)
						fail("unlinkat churn");
					churn_live[slot] = 0;
				}
			}
		}

		uint32_t idx = insert_order[k];
		const struct dentry_item *it = &dataset[idx];

		if (it->parent_idx == PARENT_FLAT) {
			if (it->is_dir) {
				if (mkdirat(flat_fd, it->name, 0755) < 0)
					fail("mkdirat flat");
			} else {
				create_empty_file_at(flat_fd, it->name);
			}
		} else {
			char rel[MAX_REL_PATH];

			format_rel_path(idx, rel);
			if (it->is_dir) {
				if (mkdirat(arena_fd, rel, 0755) < 0)
					fail("mkdirat tree");
			} else {
				create_empty_file_at(arena_fd, rel);
			}
		}
	}

	/* 构建完成时彻底清空临时 churn 目录，确保驻留目录项恰好等于测试数据集规模。 */
	for (unsigned int slot = 0; slot < CHURN_CAP; slot++) {
		if (churn_live[slot]) {
			if (unlinkat(churn_fd, churn_names[slot], 0) < 0)
				fail("unlinkat churn cleanup");
			churn_live[slot] = 0;
		}
	}
	if (close(churn_fd) < 0)
		fail("close churn_fd");
	if (unlinkat(arena_fd, "churn", AT_REMOVEDIR) < 0)
		fail("rmdir churn");

	*out_arena_fd = arena_fd;
	*out_flat_fd = flat_fd;
}

static void teardown_arena(const char *arena_path, unsigned int n,
			   int arena_fd, int flat_fd)
{
	/*
	 * flat/ 下均为叶节点，按正向创建序摘除可使单链表与双向链表均在表头 O(1) 命中；
	 * tree/ 含多层子目录，按逆拓扑序自底向上删除以满足 rmdir 非空校验。
	 */
	for (unsigned int k = 0; k < n; k++) {
		uint32_t idx = insert_order[k];
		const struct dentry_item *it = &dataset[idx];

		if (it->parent_idx == PARENT_FLAT) {
			int flags = it->is_dir ? AT_REMOVEDIR : 0;

			if (unlinkat(flat_fd, it->name, flags) < 0)
				fail("unlinkat flat teardown");
		}
	}
	for (unsigned int k = n; k > 0; k--) {
		uint32_t idx = insert_order[k - 1];
		const struct dentry_item *it = &dataset[idx];

		if (it->parent_idx != PARENT_FLAT) {
			char rel[MAX_REL_PATH];
			int flags = it->is_dir ? AT_REMOVEDIR : 0;

			format_rel_path(idx, rel);
			if (unlinkat(arena_fd, rel, flags) < 0)
				fail("unlinkat tree teardown");
		}
	}
	if (close(flat_fd) < 0)
		fail("close flat_fd");
	if (unlinkat(arena_fd, "flat", AT_REMOVEDIR) < 0 ||
	    unlinkat(arena_fd, "tree", AT_REMOVEDIR) < 0)
		fail("rmdir subroots");
	if (close(arena_fd) < 0)
		fail("close arena_fd");
	if (rmdir(arena_path) < 0)
		fail("rmdir arena");
}

/* 从候选池 pool[0..pool_len) 中分层采样 count 项（pool_len < count 时循环覆盖）并随机洗牌。 */
static void sample_stratified(const uint32_t *pool, unsigned int pool_len,
			      unsigned int count, uint64_t seed)
{
	for (unsigned int i = 0; i < count; i++) {
		unsigned int pick;

		if (pool_len <= count) {
			pick = i % pool_len;
		} else {
			unsigned int lo = (unsigned int)(((uint64_t)i * pool_len) / count);
			unsigned int hi = (unsigned int)(((uint64_t)(i + 1) * pool_len) / count);

			pick = lo + (hi > lo ? (unsigned int)(next_rand64(&seed) % (hi - lo)) : 0);
		}
		chosen[i] = pool ? pool[pick] : pick;
	}
	for (unsigned int i = count - 1; i > 0; i--) {
		unsigned int j = (unsigned int)(next_rand64(&seed) % (i + 1));
		uint32_t tmp = chosen[i];

		chosen[i] = chosen[j];
		chosen[j] = tmp;
	}
}

static void make_permutation(unsigned int count, uint64_t seed)
{
	for (unsigned int i = 0; i < count; i++)
		perm_idx[i] = i;
	for (unsigned int i = count - 1; i > 0; i--) {
		unsigned int j = (unsigned int)(next_rand64(&seed) % (i + 1));
		uint32_t tmp = perm_idx[i];

		perm_idx[i] = perm_idx[j];
		perm_idx[j] = tmp;
	}
}

static void bench_lookup_flat(int flat_fd, unsigned int batch)
{
	uint64_t seed = UINT64_C(0x9e3779b97f4a7c15) ^ ((uint64_t)batch * 97U) ^ num_flat_all;

	sample_stratified(flat_all, num_flat_all, LOOKUP_OPS, seed);
	for (unsigned int i = 0; i < LOOKUP_OPS; i++) {
		const struct dentry_item *it = &dataset[chosen[i]];

		name_queries[i] = it->name;
		want_dir[i] = it->is_dir;
	}

	long long start = now_ns();
	for (unsigned int i = 0; i < LOOKUP_OPS; i++) {
		op_results[i] = fstatat(flat_fd, name_queries[i], &stat_bufs[i & 3U], 0);
		if (batch == 0 && op_results[i] == 0) {
			int is_dir = S_ISDIR(stat_bufs[i & 3U].st_mode) != 0;

			op_results[i] = (is_dir == (int)want_dir[i]) ? 0 : -2;
		}
	}
	elapsed[LOOKUP_FLAT][batch] = now_ns() - start;

	for (unsigned int i = 0; i < LOOKUP_OPS; i++) {
		if (op_results[i] != 0)
			fail_msg("lookup_flat fstatat failed or mode mismatch");
	}
}

static void bench_lookup_tree(int arena_fd, unsigned int batch)
{
	uint64_t seed = UINT64_C(0x243f6a8885a308d3) ^ ((uint64_t)batch * 131U) ^ num_tree_all;

	sample_stratified(tree_all, num_tree_all, LOOKUP_OPS, seed);
	for (unsigned int i = 0; i < LOOKUP_OPS; i++) {
		uint32_t idx = chosen[i];

		format_rel_path(idx, tree_queries[i]);
		want_dir[i] = dataset[idx].is_dir;
	}

	long long start = now_ns();
	for (unsigned int i = 0; i < LOOKUP_OPS; i++) {
		op_results[i] = fstatat(arena_fd, tree_queries[i], &stat_bufs[i & 3U], 0);
		if (batch == 0 && op_results[i] == 0) {
			int is_dir = S_ISDIR(stat_bufs[i & 3U].st_mode) != 0;

			op_results[i] = (is_dir == (int)want_dir[i]) ? 0 : -2;
		}
	}
	elapsed[LOOKUP_TREE][batch] = now_ns() - start;

	for (unsigned int i = 0; i < LOOKUP_OPS; i++) {
		if (op_results[i] != 0)
			fail_msg("lookup_tree fstatat failed or mode mismatch");
	}
}

static void bench_open_close(int flat_fd, unsigned int batch)
{
	uint64_t seed = UINT64_C(0x13198a2e03707344) ^ ((uint64_t)batch * 173U) ^ num_flat_files;

	sample_stratified(flat_files, num_flat_files, OPEN_OPS, seed);
	for (unsigned int i = 0; i < OPEN_OPS; i++)
		name_queries[i] = dataset[chosen[i]].name;

	long long start = now_ns();
	for (unsigned int i = 0; i < OPEN_OPS; i++) {
		int fd = openat(flat_fd, name_queries[i], O_RDONLY);

		if (fd >= 0)
			op_results[i] = close(fd);
		else
			op_results[i] = -1;
	}
	elapsed[OPEN_CLOSE][batch] = now_ns() - start;

	for (unsigned int i = 0; i < OPEN_OPS; i++) {
		if (op_results[i] != 0)
			fail("open_close");
	}
}

static void bench_lookup_miss(int flat_fd, unsigned int batch)
{
	uint64_t seed = UINT64_C(0xa4093822299f31d0) ^ ((uint64_t)batch * 199U);

	make_permutation(MISS_OPS, seed);
	for (unsigned int i = 0; i < MISS_OPS; i++)
		name_queries[i] = miss_names[perm_idx[i]];

	long long start = now_ns();
	for (unsigned int i = 0; i < MISS_OPS; i++) {
		errno = 0;
		op_results[i] = fstatat(flat_fd, name_queries[i], &stat_bufs[i & 3U], 0);
		op_errnos[i] = errno;
	}
	elapsed[LOOKUP_MISS][batch] = now_ns() - start;

	for (unsigned int i = 0; i < MISS_OPS; i++) {
		if (op_results[i] != -1 || op_errnos[i] != ENOENT)
			fail_msg("lookup_miss expected ENOENT");
	}
}

static void bench_create_and_unlink(int flat_fd, unsigned int batch)
{
	uint64_t seed_c = UINT64_C(0x082efa98ec4e6c89) ^ ((uint64_t)batch * 227U);
	uint64_t seed_u = UINT64_C(0x452821e638d01377) ^ ((uint64_t)batch * 251U);

	make_permutation(UPDATE_OPS, seed_c);
	for (unsigned int i = 0; i < UPDATE_OPS; i++)
		name_queries[i] = create_names[perm_idx[i]];

	long long t0 = now_ns();
	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		int fd = openat(flat_fd, name_queries[i], O_CREAT | O_EXCL | O_RDWR, 0644);

		if (fd >= 0)
			op_results[i] = close(fd);
		else
			op_results[i] = -1;
	}
	elapsed[CREATE][batch] = now_ns() - t0;

	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		if (op_results[i] != 0)
			fail("openat create workload");
	}
	if (batch == 0) {
		for (unsigned int i = 0; i < UPDATE_OPS; i++) {
			if (fstatat(flat_fd, create_names[i], &stat_bufs[0], 0) < 0)
				fail("verify created file");
		}
	}

	make_permutation(UPDATE_OPS, seed_u);
	for (unsigned int i = 0; i < UPDATE_OPS; i++)
		name_queries[i] = create_names[perm_idx[i]];

	t0 = now_ns();
	for (unsigned int i = 0; i < UPDATE_OPS; i++)
		op_results[i] = unlinkat(flat_fd, name_queries[i], 0);
	elapsed[UNLINK][batch] = now_ns() - t0;

	for (unsigned int i = 0; i < UPDATE_OPS; i++) {
		if (op_results[i] != 0)
			fail("unlinkat workload");
	}
	if (batch == 0) {
		for (unsigned int i = 0; i < UPDATE_OPS; i++) {
			if (fstatat(flat_fd, create_names[i], &stat_bufs[0], 0) != -1 ||
			    errno != ENOENT)
				fail_msg("unlinked file remained visible in dcache");
		}
	}
}

static void bench_rename(int flat_fd, unsigned int batch)
{
	unsigned int step = num_flat_files < UPDATE_OPS ? num_flat_files : UPDATE_OPS;
	unsigned int rounds = (UPDATE_OPS + step - 1) / step;
	unsigned int done = 0;
	long long rename_ns = 0;

	for (unsigned int r = 0; r < rounds; r++) {
		unsigned int count = UPDATE_OPS - done < step ? UPDATE_OPS - done : step;
		uint64_t seed = UINT64_C(0xbe5466cf34e90c6c) ^ ((uint64_t)batch * 277U + r * 37U);

		/* 无重复分层抽取 count 个已有普通文件，测试改名及哈希桶重定位。 */
		for (unsigned int i = 0; i < count; i++) {
			unsigned int lo = (unsigned int)(((uint64_t)i * num_flat_files) / count);
			unsigned int hi = (unsigned int)(((uint64_t)(i + 1) * num_flat_files) / count);
			unsigned int pick = lo + (hi > lo ? (unsigned int)(next_rand64(&seed) % (hi - lo)) : 0);

			chosen[i] = flat_files[pick];
		}
		for (unsigned int i = count - 1; i > 0; i--) {
			unsigned int j = (unsigned int)(next_rand64(&seed) % (i + 1));
			uint32_t tmp = chosen[i];

			chosen[i] = chosen[j];
			chosen[j] = tmp;
		}
		for (unsigned int i = 0; i < count; i++)
			name_queries[i] = dataset[chosen[i]].name;

		long long t0 = now_ns();
		for (unsigned int i = 0; i < count; i++)
			op_results[i] = renameat(flat_fd, name_queries[i],
						 flat_fd, rename_names[i]);
		rename_ns += now_ns() - t0;

		for (unsigned int i = 0; i < count; i++) {
			if (op_results[i] != 0)
				fail("renameat forward");
		}
		if (batch == 0 && r == 0) {
			/* 校验新名字可命中且旧名字已从 dentry 索引彻底摘除。 */
			for (unsigned int i = 0; i < count; i++) {
				if (fstatat(flat_fd, rename_names[i], &stat_bufs[0], 0) < 0)
					fail("verify renamed target");
				if (fstatat(flat_fd, name_queries[i], &stat_bufs[0], 0) != -1 ||
				    errno != ENOENT)
					fail_msg("stale dentry remained under old name after rename");
			}
		}

		/* 恢复原始文件名，保持跨批目录项集合完全不变。 */
		for (unsigned int i = 0; i < count; i++) {
			if (renameat(flat_fd, rename_names[i], flat_fd, name_queries[i]) < 0)
				fail("renameat restore");
		}
		if (batch == 0 && r == 0) {
			for (unsigned int i = 0; i < count; i++) {
				if (fstatat(flat_fd, name_queries[i], &stat_bufs[0], 0) < 0)
					fail("verify restored name");
				if (fstatat(flat_fd, rename_names[i], &stat_bufs[0], 0) != -1 ||
				    errno != ENOENT)
					fail_msg("temporary rename target remained visible");
			}
		}
		done += count;
	}
	elapsed[RENAME][batch] = rename_ns;
}

/*
 * Minux 与 Linux 直接使用内核 getdents64 系统调用配合静态缓冲区顺序枚举目录，
 * 零堆内存分配；macOS 无 getdents64，回退到标准 fdopendir / readdir。
 */
static uint32_t scan_flat_dir_once(int arena_fd)
{
	int fd = openat(arena_fd, "flat", O_RDONLY | O_DIRECTORY);

	if (fd < 0)
		fail("openat flat readdir");

#if defined(MINUX_USER_DIRENT_H)
	uint32_t entries = 0;

	for (;;) {
		ssize_t got = getdents64(fd, dirent_buf, sizeof(dirent_buf));

		if (got < 0)
			fail("getdents64");
		if (got == 0)
			break;
		size_t off = 0;

		while (off < (size_t)got) {
			const struct minux_dirent64 *d = (const void *)(dirent_buf + off);

			if (d->d_reclen == 0 || d->d_reclen > (size_t)got - off)
				fail_msg("corrupt minux_dirent64 record");
			entries++;
			off += d->d_reclen;
		}
	}
	if (close(fd) < 0)
		fail("close flat readdir");
	return entries;
#elif defined(__linux__)
	struct linux_dirent64_hdr {
		uint64_t d_ino;
		int64_t d_off;
		unsigned short d_reclen;
		unsigned char d_type;
		char d_name[];
	};
	uint32_t entries = 0;

	for (;;) {
		long got = syscall(SYS_getdents64, fd, dirent_buf, sizeof(dirent_buf));

		if (got < 0)
			fail("SYS_getdents64");
		if (got == 0)
			break;
		size_t off = 0;

		while (off < (size_t)got) {
			const struct linux_dirent64_hdr *d = (const void *)(dirent_buf + off);

			if (d->d_reclen == 0 || d->d_reclen > (size_t)got - off)
				fail_msg("corrupt linux_dirent64 record");
			entries++;
			off += d->d_reclen;
		}
	}
	if (close(fd) < 0)
		fail("close flat readdir");
	return entries;
#else
	DIR *dir = fdopendir(fd);
	uint32_t entries = 0;

	if (!dir)
		fail("fdopendir");
	for (;;) {
		errno = 0;
		if (!readdir(dir)) {
			if (errno != 0)
				fail("readdir");
			break;
		}
		entries++;
	}
	if (closedir(dir) < 0)
		fail("closedir");
	return entries;
#endif
}

static void bench_readdir(int arena_fd, unsigned int batch)
{
	uint32_t counts[READDIR_OPS];
	uint32_t expected = num_flat_all + 2U; /* 包含 "." 与 ".." */

	long long start = now_ns();
	for (unsigned int i = 0; i < READDIR_OPS; i++)
		counts[i] = scan_flat_dir_once(arena_fd);
	elapsed[READDIR][batch] = now_ns() - start;

	for (unsigned int i = 0; i < READDIR_OPS; i++) {
		if (counts[i] != expected) {
			fprintf(stderr, "dentry_bench: expected %u dirents in flat/, got %u\n",
				expected, counts[i]);
			exit(EXIT_FAILURE);
		}
	}
}

static void run_driver(enum driver drv, int arena_fd, int flat_fd, unsigned int batch)
{
	switch (drv) {
	case DRV_LOOKUP_FLAT:
		bench_lookup_flat(flat_fd, batch);
		break;
	case DRV_LOOKUP_TREE:
		bench_lookup_tree(arena_fd, batch);
		break;
	case DRV_OPEN_CLOSE:
		bench_open_close(flat_fd, batch);
		break;
	case DRV_LOOKUP_MISS:
		bench_lookup_miss(flat_fd, batch);
		break;
	case DRV_CREATE_UNLINK:
		bench_create_and_unlink(flat_fd, batch);
		break;
	case DRV_RENAME:
		bench_rename(flat_fd, batch);
		break;
	case DRV_READDIR:
		bench_readdir(arena_fd, batch);
		break;
	default:
		break;
	}
}

static long long median_ns_per_op(const long long *series, unsigned int batches, unsigned int ops)
{
	long long sorted[FULL_BATCHES];

	for (unsigned int i = 0; i < batches; i++)
		sorted[i] = series[i + 1];
	qsort(sorted, batches, sizeof(sorted[0]), compare_ll);
	return (sorted[batches / 2] + ops / 2) / ops;
}

static void print_summary(unsigned int n, unsigned int batches,
			  const struct mem_snapshot *mem_before,
			  const struct mem_snapshot *mem_loaded,
			  const struct mem_snapshot *mem_after,
			  long long build_ns, long long teardown_ns)
{
	printf("\nDentries: %u (flat=%u, tree=%u across %u dirs, heap_names=%u). Median ns/op across %u batches:\n",
	       n, num_flat_all, num_tree_all, num_tree_dirs, num_heap_names, batches);
	printf("%14s %12s\n", "workload", "median_ns");
	for (unsigned int w = 0; w < CASES; w++) {
		unsigned int ops = workload_ops((enum workload)w);

		printf("%14s %12lld\n", names[w], median_ns_per_op(elapsed[w], batches, ops));
	}
	printf("Arena lifecycle: build=%lld.%03lld ms (%lld ns/entry), teardown=%lld.%03lld ms\n",
	       build_ns / 1000000LL, (build_ns % 1000000LL) / 1000LL, build_ns / (long long)n,
	       teardown_ns / 1000000LL, (teardown_ns % 1000000LL) / 1000LL);
	if (mem_before->valid && mem_loaded->valid && mem_after->valid) {
		long long dataset_kb = (long long)mem_before->free_kb - (long long)mem_loaded->free_kb;
		long long retained_kb = (long long)mem_before->free_kb - (long long)mem_after->free_kb;

		printf("Memory (/proc/meminfo): total=%llu kB, free_before=%llu kB, free_loaded=%llu kB, free_after=%llu kB (dataset=%lld kB, retained=%lld kB)\n",
		       mem_before->total_kb, mem_before->free_kb,
		       mem_loaded->free_kb, mem_after->free_kb,
		       dataset_kb, retained_kb);
	}
	fflush(stdout);
}

static void usage(const char *prog)
{
	fprintf(stderr, "Usage: %s [--smoke] [--dentries N] [--dump-dataset]\n", prog);
	exit(EXIT_FAILURE);
}

int main(int argc, char **argv)
{
	int smoke = 0;
	int dump = 0;
	unsigned int n = DEFAULT_DENTRIES;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--smoke") == 0) {
			smoke = 1;
		} else if (strcmp(argv[i], "--dump-dataset") == 0) {
			dump = 1;
		} else if (strcmp(argv[i], "--dentries") == 0 && i + 1 < argc) {
			char *end = NULL;
			unsigned long v = strtoul(argv[++i], &end, 10);

			if (!end || *end != '\0' || v < MIN_DENTRIES || v > MAX_DENTRIES)
				usage(argv[0]);
			n = (unsigned int)v;
		} else {
			usage(argv[0]);
		}
	}

	pretouch_buffers();
	generate_dataset(n);
	if (dump) {
		dump_dataset_summary(n);
		return 0;
	}

	unsigned int batches = smoke ? 1 : FULL_BATCHES;
	char arena_path[40];
	struct mem_snapshot mem_before, mem_loaded, mem_after;
	int arena_fd = -1, flat_fd = -1;

	snprintf(arena_path, sizeof(arena_path), "/tmp/db_%d", (int)getpid());

	printf("dentry_begin %s %u %u %u %u %u %016llx\n",
	       smoke ? "smoke" : "full", batches, n,
	       num_flat_all, num_tree_dirs, num_heap_names,
	       (unsigned long long)DATASET_SEED);
	fflush(stdout);

	sample_meminfo(&mem_before);
	long long t_build = now_ns();
	build_arena(arena_path, n, &arena_fd, &flat_fd);
	long long build_ns = now_ns() - t_build;
	sample_meminfo(&mem_loaded);

	/*
	 * 第 0 批完整预热并逐项核对文件类型、rename 旧名失效、unlink 摘除及目录条数；
	 * 第 1..batches 批轮换 7 个驱动的执行顺序，消除固定顺序漂移。
	 */
	for (unsigned int batch = 0; batch <= batches; batch++) {
		for (unsigned int k = 0; k < DRIVERS; k++)
			run_driver((enum driver)((batch + k) % DRIVERS),
				   arena_fd, flat_fd, batch);
	}

	long long t_teardown = now_ns();
	teardown_arena(arena_path, n, arena_fd, flat_fd);
	long long teardown_ns = now_ns() - t_teardown;
	sample_meminfo(&mem_after);

	for (unsigned int w = 0; w < CASES; w++) {
		unsigned int ops = workload_ops((enum workload)w);

		printf("dentry_ns %u %s %u", n, names[w], ops);
		for (unsigned int b = 1; b <= batches; b++) {
			if (elapsed[w][b] <= 0)
				fail_msg("non-positive elapsed sample");
			printf(" %lld", elapsed[w][b]);
		}
		putchar('\n');
	}
	if (mem_before.valid && mem_loaded.valid && mem_after.valid) {
		printf("dentry_mem %u %llu %llu %llu %llu %lld %lld\n",
		       n, mem_before.total_kb, mem_before.free_kb,
		       mem_loaded.free_kb, mem_after.free_kb,
		       build_ns, teardown_ns);
	} else {
		printf("dentry_lifecycle %u %lld %lld\n", n, build_ns, teardown_ns);
	}
	puts("dentry_end");
	if (!smoke)
		print_summary(n, batches, &mem_before, &mem_loaded, &mem_after,
			      build_ns, teardown_ns);
	fflush(stdout);
	return 0;
}
