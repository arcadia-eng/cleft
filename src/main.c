#include "cleft.h"
#include "util.h"
#include "dedupe.h"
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
    puts(
        "usage: cleft [-C <dir>] <cmd> [args]\n"
        "add|list|lock|unlock|move|remove|repair|prune|include|doctor|dedupe\n"
        "add: --verify=stat|hash --[no-]include --require-cow --index-version=2|3|4 --json\n"
        "dedupe: --apply --json -q"
    );
}

typedef struct {
    const char *name;
    uint16_t val_off;
    uint16_t exp_off;
    uint8_t flags;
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
                delegate_flag:
                    return delegate_cli_add(argc, argv, i + 1, opts.require_cow, opts.json_output, "flag_delegated");
                }
                i = next_i;
                continue;
            }
            static const add_bool_opt k_bool_opts[11] = {
                {"detach", (uint16_t)offsetof(cleft_add_opts, detach), UINT16_MAX, 0},
                {"quiet", (uint16_t)offsetof(cleft_add_opts, quiet), UINT16_MAX, 0},
                {"checkout", (uint16_t)offsetof(cleft_add_opts, no_checkout), UINT16_MAX, 3},
                {"lock", (uint16_t)offsetof(cleft_add_opts, lock), UINT16_MAX, 0},
                {"orphan", (uint16_t)offsetof(cleft_add_opts, orphan), UINT16_MAX, 0},
                {"track", (uint16_t)offsetof(cleft_add_opts, track_value), (uint16_t)offsetof(cleft_add_opts, track_explicit), 1},
                {"guess-remote", (uint16_t)offsetof(cleft_add_opts, guess_remote_value), (uint16_t)offsetof(cleft_add_opts, guess_remote_explicit), 1},
                {"relative-paths", (uint16_t)offsetof(cleft_add_opts, relative_paths_value), (uint16_t)offsetof(cleft_add_opts, relative_paths_explicit), 1},
                {"include", (uint16_t)offsetof(cleft_add_opts, include_ignored), (uint16_t)offsetof(cleft_add_opts, include_explicit), 1},
                {"require-cow", (uint16_t)offsetof(cleft_add_opts, require_cow), UINT16_MAX, 0},
                {"json", (uint16_t)offsetof(cleft_add_opts, json_output), UINT16_MAX, 0}
            };
            bool matched = false;
            if (strcmp(a, "--force") == 0) {
                opts.force++;
                matched = true;
            } else {
                bool neg = strncmp(a + 2, "no-", 3) == 0;
                const char *bare = a + (neg ? 5 : 2);
                for (size_t k = 0; k < 11; k++) {
                    if ((!neg || (k_bool_opts[k].flags & 1u) != 0u) && strcmp(bare, k_bool_opts[k].name) == 0) {
                        bool inv = (k_bool_opts[k].flags & 2u) != 0u;
                        *(bool *)((char *)&opts + k_bool_opts[k].val_off) = neg ? inv : !inv;
                        if (k_bool_opts[k].exp_off != UINT16_MAX) {
                            *(bool *)((char *)&opts + k_bool_opts[k].exp_off) = true;
                        }
                        matched = true;
                        break;
                    }
                }
            }
            static const char *const k_val_opts[3] = {"--reason", "--verify", "--index-version"};
            for (int k = 0; !matched && k < 3; k++) {
                const char *v = NULL;
                int pr = parse_opt_value(argc, argv, &i, k_val_opts[k], &v);
                if (pr < 0) {
                    return 129;
                }
                if (pr > 0) {
                    if (k == 0) {
                        opts.lock_reason = v;
                    } else if (k == 1) {
                        static const char *const k_vm[2] = {"stat", "hash"};
                        int vm = cleft_str_index(v, k_vm, 2, false);
                        if (vm < 0) {
                            fprintf(stderr, "error: unknown --verify mode '%s'\n", v);
                            return 129;
                        }
                        opts.verify_mode = vm == 1 ? CLEFT_VERIFY_HASH : CLEFT_VERIFY_STAT;
                    } else {
                        int iv = (int)strtol(v, NULL, 10);
                        if (iv < 2 || iv > 4) {
                            fprintf(stderr, "error: --index-version must be 2, 3, or 4\n");
                            return 129;
                        }
                        opts.index_version_override = iv;
                    }
                    matched = true;
                }
            }
            if (!matched) {
                goto delegate_flag;
            }
            continue;
        }
        if (pos_count == 0) {
            opts.dest_path = a;
        } else if (pos_count == 1) {
            opts.commit_ish = a;
        } else {
            goto delegate_flag;
        }
        pos_count++;
    }

    if ((seen_b && seen_B) || (opts.detach && opts.new_branch != NULL)) {
        fprintf(stderr, "fatal: %s\n", "options '-b', '-B', and '--detach' cannot be used together");
        return 128;
    }
    if (opts.lock_reason != NULL && !opts.lock) {
        fprintf(stderr, "fatal: %s\n", "the option '--reason' requires '--lock'");
        return 128;
    }
    if (pos_count == 0) {
        return delegate_cli_add(argc, argv, argc, opts.require_cow, opts.json_output, "missing_path");
    }
    return cleft_cmd_add(&opts);
}

CLEFT_MAIN_COLD int main(int argc, char **argv) {
    int argi = 1;
    while (argi < argc && argv[argi][0] == '-' && argv[argi][1] == 'C') {
        const char *dir = argv[argi][2] != '\0' ? argv[argi] + 2 : NULL;
        if (dir == NULL) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "No directory given for -C.\n");
                return 129;
            }
            dir = argv[++argi];
        }
        argi++;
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

    static const char *const k_cmds[10] = {
        "-h", "--help", "help", "-V", "--version", "version", "add", "dedupe", "doctor", "include"
    };
    int ci = cleft_str_index(argv[1], k_cmds, 10, false);
    if (ci >= 0 && ci < 6) {
        if (ci < 3) {
            print_usage();
        } else {
            printf("cleft %s\n", CLEFT_VERSION);
        }
        return 0;
    }
    if (ci == 6) {
        return parse_and_run_add(argc, argv);
    }
    if (ci >= 7) {
        cleft_dedupe_opts opts;
        memset(&opts, 0, sizeof(opts));
        const char *extra_arg = NULL;
        static const char *const k_df[4] = {"--apply", "--json", "-q", "--quiet"};
        for (int i = 2; i < argc; i++) {
            int di = cleft_str_index(argv[i], k_df, 4, false);
            if (ci == 7 && di == 0) {
                opts.apply = true;
            } else if (di == 1) {
                opts.json_output = true;
            } else if (ci == 7 && di >= 2) {
                opts.quiet = true;
            } else if (extra_arg == NULL) {
                extra_arg = argv[i];
            }
        }
        if (ci == 7) {
            if (extra_arg != NULL) {
                char msg[256];
                snprintf(msg, sizeof(msg), "unknown option '%s' for 'cleft dedupe'", extra_arg);
                cleft_dedupe_emit_error(opts.json_output, msg);
                return 128;
            }
            return cleft_cmd_dedupe(&opts);
        }
        if (ci == 8) {
            return cleft_cmd_doctor(opts.json_output);
        }
        if (extra_arg == NULL) {
            fprintf(stderr, "usage: cleft include [--json] <path>\n");
            return 1;
        }
        return cleft_cmd_include(extra_arg, opts.json_output);
    }
    cleft_exec_git_worktree(argc, argv);
    return 127;
}
