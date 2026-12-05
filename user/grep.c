#include <errno.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct pattern_node {
	const char *text;
	regex_t re;
	int compiled;
	struct pattern_node *next;
};

struct grep_opts {
	int extended;
	int fixed;
	int icase;
	int invert;
	int show_lineno;
	int count_only;
	int list_files;
	int quiet;
	int show_filename;
};

static int add_pattern(struct pattern_node **head, struct pattern_node **tail, const char *text)
{
	struct pattern_node *node = calloc(1, sizeof(*node));

	if (!node)
		return -1;
	node->text = text;
	if (*tail)
		(*tail)->next = node;
	else
		*head = node;
	*tail = node;
	return 0;
}

static int line_matches(const struct pattern_node *pats, const struct grep_opts *opts,
			const char *line)
{
	for (const struct pattern_node *p = pats; p; p = p->next) {
		int hit;

		if (opts->fixed) {
			if (!p->text[0])
				hit = 1;
			else if (opts->icase)
				hit = strcasestr(line, p->text) != NULL;
			else
				hit = strstr(line, p->text) != NULL;
		} else {
			hit = regexec(&p->re, line, 0, NULL, 0) == REG_OK;
		}
		if (hit)
			return 1;
	}
	return 0;
}

static int grep_stream(const char *prog, FILE *fp, const char *name,
		       const struct pattern_node *pats, const struct grep_opts *opts,
		       int *any_match)
{
	char *buf = NULL;
	size_t cap = 0;
	size_t lineno = 0;
	size_t matches = 0;
	int err = 0;

	for (;;) {
		ssize_t n = getline(&buf, &cap, fp);

		if (n < 0) {
			if (ferror(fp)) {
				fprintf(stderr, "%s: read %s: %s\n", prog, name, strerror(errno));
				err = 1;
			}
			break;
		}
		lineno++;
		int had_nl = n > 0 && buf[n - 1] == '\n';

		if (had_nl)
			buf[n - 1] = '\0';

		int hit = line_matches(pats, opts, buf);

		if (opts->invert)
			hit = !hit;
		if (!hit)
			continue;

		*any_match = 1;
		matches++;
		if (opts->quiet) {
			free(buf);
			return 0;
		}
		if (opts->list_files) {
			printf("%s\n", name);
			free(buf);
			return 0;
		}
		if (opts->count_only)
			continue;

		if (opts->show_filename)
			printf("%s:", name);
		if (opts->show_lineno)
			printf("%zu:", lineno);
		fputs(buf, stdout);
		putchar('\n');
	}

	if (opts->count_only && !opts->quiet && !opts->list_files) {
		if (opts->show_filename)
			printf("%s:", name);
		printf("%zu\n", matches);
	}
	free(buf);
	return err;
}

static void free_patterns(struct pattern_node *pats)
{
	while (pats) {
		struct pattern_node *next = pats->next;

		if (pats->compiled)
			regfree(&pats->re);
		free(pats);
		pats = next;
	}
}

int main(int argc, char *argv[])
{
	const char *prog = argc > 0 && argv[0] ? argv[0] : "grep";
	struct grep_opts opts = { 0 };
	struct pattern_node *pats = NULL, *tail = NULL;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (!strcmp(argv[argi], "--")) {
			argi++;
			break;
		}
		for (const char *p = argv[argi] + 1; *p; p++) {
			switch (*p) {
			case 'E':
				opts.extended = 1;
				opts.fixed = 0;
				break;
			case 'F':
				opts.fixed = 1;
				opts.extended = 0;
				break;
			case 'i':
				opts.icase = 1;
				break;
			case 'v':
				opts.invert = 1;
				break;
			case 'n':
				opts.show_lineno = 1;
				break;
			case 'c':
				opts.count_only = 1;
				break;
			case 'l':
				opts.list_files = 1;
				break;
			case 'q':
				opts.quiet = 1;
				break;
			case 'e': {
				const char *pat = p[1] ? p + 1
						       : (++argi < argc ? argv[argi] : NULL);

				if (!pat) {
					fprintf(stderr, "usage: %s [-EFivnclq] [-e pattern] [pattern] [file ...]\n",
						prog);
					free_patterns(pats);
					return 2;
				}
				if (add_pattern(&pats, &tail, pat) < 0) {
					fprintf(stderr, "%s: %s\n", prog, strerror(ENOMEM));
					free_patterns(pats);
					return 2;
				}
				goto next_arg;
			}
			default:
				fprintf(stderr, "usage: %s [-EFivnclq] [-e pattern] [pattern] [file ...]\n",
					prog);
				free_patterns(pats);
				return 2;
			}
		}
next_arg:
		argi++;
	}

	if (!pats) {
		if (argi >= argc) {
			fprintf(stderr, "usage: %s [-EFivnclq] [-e pattern] [pattern] [file ...]\n",
				prog);
			return 2;
		}
		if (add_pattern(&pats, &tail, argv[argi++]) < 0) {
			fprintf(stderr, "%s: %s\n", prog, strerror(ENOMEM));
			return 2;
		}
	}

	if (!opts.fixed) {
		int cflags = REG_NOSUB | (opts.extended ? REG_EXTENDED : 0) |
			     (opts.icase ? REG_ICASE : 0);

		for (struct pattern_node *p = pats; p; p = p->next) {
			int rc = regcomp(&p->re, p->text, cflags);

			if (rc != REG_OK) {
				char errbuf[128];

				regerror(rc, &p->re, errbuf, sizeof(errbuf));
				fprintf(stderr, "%s: %s\n", prog, errbuf);
				free_patterns(pats);
				return 2;
			}
			p->compiled = 1;
		}
	}

	int nfiles = argc - argi;
	int any_match = 0;
	int had_error = 0;

	opts.show_filename = nfiles > 1;
	if (nfiles == 0) {
		had_error |= grep_stream(prog, stdin, "<stdin>", pats, &opts, &any_match);
	} else {
		for (int i = argi; i < argc; i++) {
			const char *path = argv[i];
			FILE *fp = !strcmp(path, "-") ? stdin : fopen(path, "r");

			if (!fp) {
				if (!opts.quiet)
					fprintf(stderr, "%s: %s: %s\n", prog, path, strerror(errno));
				had_error = 1;
				continue;
			}
			had_error |= grep_stream(prog, fp, !strcmp(path, "-") ? "<stdin>" : path,
						 pats, &opts, &any_match);
			if (fp != stdin)
				fclose(fp);
			if (opts.quiet && any_match)
				break;
		}
	}

	free_patterns(pats);
	if (fflush(stdout) == EOF || ferror(stdout))
		had_error = 1;
	if (opts.quiet && any_match)
		return 0;
	if (had_error)
		return 2;
	return any_match ? 0 : 1;
}
