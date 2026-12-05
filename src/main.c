#include "cleft.h"
#include "util.h"
#include "worktree.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_MAIN_COLD __attribute__((cold, minsize))
#else
#define CLEFT_MAIN_COLD __attribute__((cold))
#endif

static CLEFT_MAIN_COLD void print_usage(void) {
    printf(
        "usage: cleft [-C <path>] <command> [<args>]\n\n"
        "commands:\n"
        "  add [options] <path> [<commit-ish>]  create a worktree with copy-on-write cloning\n"
        "  list | lock | unlock | move | remove | repair | prune\n"
        "                                       passthrough to git worktree\n"
        "  include <worktree-path>              clone .cleftinclude/.worktreeinclude entries into an existing worktree\n"
        "  doctor [--json]                      probe filesystem copy-on-write capability\n\n"
        "add options (in addition to git worktree add options):\n"
        "  --verify=stat|hash                   donor verification mode (default: stat)\n"
        "  --include / --no-include             clone git-ignored paths in .cleftinclude/.worktreeinclude (default: on; cleft.autoInclude)\n"
        "  --require-cow                        fail instead of falling back to git worktree add\n"
        "  --index-version=2|3|4                override written Git index version\n"
        "  --json                               emit machine-readable JSON result\n"
    );
}

static bool str_in_list(const char *s, const char *const *list, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(s, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct {
    const char *name;
    uint16_t val_off;
    uint16_t exp_off;
    bool val;
} add_bool_opt;

static CLEFT_MAIN_COLD int parse_opt_value(
    int argc,
    char **argv,
    int *i,
    const char *opt_name,
    const char **val_out
) {
    const char *a = argv[*i];
    size_t nlen = strlen(opt_name);
    if (strncmp(a, opt_name, nlen) != 0) {
        return 0;
    }
    if (a[nlen] == '=') {
        *val_out = a + nlen + 1;
        return 1;
    }
    if (a[nlen] != '\0') {
        return 0;
    }
    if (*i + 1 >= argc) {
        fprintf(stderr, "error: option '%s' requires a value\n", opt_name);
        return -1;
    }
    *val_out = argv[++(*i)];
    return 1;
}

static CLEFT_MAIN_COLD __attribute__((noinline)) int delegate_cli_add(
    int argc,
    char **argv,
    int scan_start,
    bool require_cow,
    bool json_out,
    const char *reason
) {
    for (int i = scan_start; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            break;
        }
        if (strcmp(argv[i], "--require-cow") == 0) {
            require_cow = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            json_out = true;
        }
    }
    if (require_cow) {
        return cleft_refuse_require_cow(json_out, reason);
    }
    cleft_exec_git_worktree(argc, argv);
    return 127;
}

static CLEFT_MAIN_COLD int parse_and_run_add(int argc, char **argv) {
    cleft_add_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.orig_argc = argc;
    opts.orig_argv = argv;

    bool end_of_opts = false;
    bool seen_b = false;
    bool seen_B = false;
    int pos_count = 0;

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (!end_of_opts && strcmp(a, "--") == 0) {
            end_of_opts = true;
            continue;
        }
        if (!end_of_opts && a[0] == '-' && a[1] != '\0') {
            if (a[1] != '-') {
                cleft_add_opts saved = opts;
                bool saved_b = seen_b;
                bool saved_B = seen_B;
                bool ok = true;
                int next_i = i;
                for (size_t j = 1; a[j] != '\0'; j++) {
                    char c = a[j];
                    if (c == 'f') {
                        opts.force++;
                    } else if (c == 'd') {
                        opts.detach = true;
                    } else if (c == 'q') {
                        opts.quiet = true;
                    } else if (c == 'b' || c == 'B') {
                        if (c == 'B') {
                            seen_B = true;
                            opts.force_branch = true;
                        } else {
                            seen_b = true;
                            opts.force_branch = false;
                        }
                        if (a[j + 1] != '\0') {
                            opts.new_branch = a + j + 1;
                        } else {
                            if (next_i + 1 >= argc) {
                                fprintf(stderr, "error: switch '%c' requires a value\n", c);
                                return 129;
                            }
                            opts.new_branch = argv[++next_i];
                        }
                        break;
                    } else {
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    opts = saved;
                    seen_b = saved_b;
                    seen_B = saved_B;
                    return delegate_cli_add(argc, argv, i + 1, opts.require_cow, opts.json_output, "flag_delegated");
                }
                i = next_i;
                continue;
            }
            static const add_bool_opt k_bool_opts[16] = {
                {"--detach", (uint16_t)offsetof(cleft_add_opts, detach), UINT16_MAX, true},
                {"--quiet", (uint16_t)offsetof(cleft_add_opts, quiet), UINT16_MAX, true},
                {"--checkout", (uint16_t)offsetof(cleft_add_opts, no_checkout), UINT16_MAX, false},
                {"--no-checkout", (uint16_t)offsetof(cleft_add_opts, no_checkout), UINT16_MAX, true},
                {"--lock", (uint16_t)offsetof(cleft_add_opts, lock), UINT16_MAX, true},
                {"--orphan", (uint16_t)offsetof(cleft_add_opts, orphan), UINT16_MAX, true},
                {"--track", (uint16_t)offsetof(cleft_add_opts, track_value), (uint16_t)offsetof(cleft_add_opts, track_explicit), true},
                {"--no-track", (uint16_t)offsetof(cleft_add_opts, track_value), (uint16_t)offsetof(cleft_add_opts, track_explicit), false},
                {"--guess-remote", (uint16_t)offsetof(cleft_add_opts, guess_remote_value), (uint16_t)offsetof(cleft_add_opts, guess_remote_explicit), true},
                {"--no-guess-remote", (uint16_t)offsetof(cleft_add_opts, guess_remote_value), (uint16_t)offsetof(cleft_add_opts, guess_remote_explicit), false},
                {"--relative-paths", (uint16_t)offsetof(cleft_add_opts, relative_paths_value), (uint16_t)offsetof(cleft_add_opts, relative_paths_explicit), true},
                {"--no-relative-paths", (uint16_t)offsetof(cleft_add_opts, relative_paths_value), (uint16_t)offsetof(cleft_add_opts, relative_paths_explicit), false},
                {"--include", (uint16_t)offsetof(cleft_add_opts, include_ignored), (uint16_t)offsetof(cleft_add_opts, include_explicit), true},
                {"--no-include", (uint16_t)offsetof(cleft_add_opts, include_ignored), (uint16_t)offsetof(cleft_add_opts, include_explicit), false},
                {"--require-cow", (uint16_t)offsetof(cleft_add_opts, require_cow), UINT16_MAX, true},
                {"--json", (uint16_t)offsetof(cleft_add_opts, json_output), UINT16_MAX, true}
            };
            bool matched = false;
            if (strcmp(a, "--force") == 0) {
                opts.force++;
                matched = true;
            } else {
                for (size_t k = 0; k < 16; k++) {
                    if (strcmp(a, k_bool_opts[k].name) == 0) {
                        *(bool *)((char *)&opts + k_bool_opts[k].val_off) = k_bool_opts[k].val;
                        if (k_bool_opts[k].exp_off != UINT16_MAX) {
                            *(bool *)((char *)&opts + k_bool_opts[k].exp_off) = true;
                        }
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                const char *v = NULL;
                int pr = parse_opt_value(argc, argv, &i, "--reason", &v);
                if (pr < 0) {
                    return 129;
                }
                if (pr > 0) {
                    opts.lock_reason = v;
                    matched = true;
                }
            }
            if (!matched) {
                const char *v = NULL;
                int pr = parse_opt_value(argc, argv, &i, "--verify", &v);
                if (pr < 0) {
                    return 129;
                }
                if (pr > 0) {
                    if (strcmp(v, "hash") == 0) {
                        opts.verify_mode = CLEFT_VERIFY_HASH;
                    } else if (strcmp(v, "stat") == 0) {
                        opts.verify_mode = CLEFT_VERIFY_STAT;
                    } else {
                        fprintf(stderr, "error: unknown --verify mode '%s'\n", v);
                        return 129;
                    }
                    matched = true;
                }
            }
            if (!matched) {
                const char *v = NULL;
                int pr = parse_opt_value(argc, argv, &i, "--index-version", &v);
                if (pr < 0) {
                    return 129;
                }
                if (pr > 0) {
                    int iv = atoi(v);
                    if (iv < 2 || iv > 4) {
                        fprintf(stderr, "error: --index-version must be 2, 3, or 4\n");
                        return 129;
                    }
                    opts.index_version_override = iv;
                    matched = true;
                }
            }
            if (!matched) {
                return delegate_cli_add(argc, argv, i + 1, opts.require_cow, opts.json_output, "flag_delegated");
            }
            continue;
        }
        if (pos_count == 0) {
            opts.dest_path = a;
        } else if (pos_count == 1) {
            opts.commit_ish = a;
        } else {
            return delegate_cli_add(argc, argv, i + 1, opts.require_cow, opts.json_output, "flag_delegated");
        }
        pos_count++;
    }

    if ((seen_b && seen_B) || (opts.detach && opts.new_branch != NULL)) {
        fprintf(stderr, "fatal: options '-b', '-B', and '--detach' cannot be used together\n");
        return 128;
    }
    if (opts.lock_reason != NULL && !opts.lock) {
        fprintf(stderr, "fatal: the option '--reason' requires '--lock'\n");
        return 128;
    }
    if (pos_count == 0) {
        return delegate_cli_add(argc, argv, argc, opts.require_cow, opts.json_output, "missing_path");
    }
    return cleft_cmd_add(&opts);
}

CLEFT_MAIN_COLD int main(int argc, char **argv) {
    int argi = 1;
    while (argi < argc) {
        const char *a = argv[argi];
        const char *dir = NULL;
        if (strcmp(a, "-C") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "No directory given for -C.\n");
                return 129;
            }
            dir = argv[argi + 1];
            argi += 2;
        } else if (strncmp(a, "-C", 2) == 0 && a[2] != '\0') {
            dir = a + 2;
            argi += 1;
        } else {
            break;
        }
        if (dir[0] != '\0' && chdir(dir) != 0) {
            fprintf(stderr, "fatal: cannot change to '%s': %s\n", dir, strerror(errno));
            return 128;
        }
    }
    if (argi >= argc) {
        print_usage();
        return 1;
    }
    if (argi > 1) {
        argv[argi - 1] = argv[0];
        argv += (argi - 1);
        argc -= (argi - 1);
    }

    const char *cmd = argv[1];
    static const char *const k_help[3] = {"-h", "--help", "help"};
    static const char *const k_ver[3] = {"-V", "--version", "version"};
    static const char *const k_pass[7] = {"list", "lock", "unlock", "move", "remove", "repair", "prune"};
    if (str_in_list(cmd, k_help, 3)) {
        print_usage();
        return 0;
    }
    if (str_in_list(cmd, k_ver, 3)) {
        printf("cleft %s\n", CLEFT_VERSION);
        return 0;
    }
    if (strcmp(cmd, "add") == 0) {
        return parse_and_run_add(argc, argv);
    }
    if (str_in_list(cmd, k_pass, 7)) {
        cleft_exec_git_worktree(argc, argv);
    }
    if (strcmp(cmd, "doctor") == 0) {
        bool json_out = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) {
                json_out = true;
            }
        }
        return cleft_cmd_doctor(json_out);
    }
    if (strcmp(cmd, "include") == 0) {
        bool json_out = false;
        const char *target = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) {
                json_out = true;
            } else if (target == NULL) {
                target = argv[i];
            }
        }
        if (target == NULL) {
            fprintf(stderr, "usage: cleft include [--json] <worktree-path>\n");
            return 1;
        }
        return cleft_cmd_include(target, json_out);
    }
    cleft_exec_git_worktree(argc, argv);
    return 127;
}
