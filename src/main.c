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

static CLEFT_MAIN_COLD __attribute__((noinline)) int delegate_cli_add(
    int argc,
    char **argv,
    int scan_start,
    bool require_cow,
    bool json_out,
    const char *reason
) {
    static const char *const k_scan[3] = {"--", "--require-cow", "--json"};
    for (int i = scan_start; i < argc; i++) {
        int si = cleft_str_index(argv[i], k_scan, 3, false);
        if (si == 0) {
            break;
        }
        if (si == 1) {
            require_cow = true;
        } else if (si == 2) {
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
    unsigned bmask = 0;
    int pos_count = 0;

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (!end_of_opts && a[0] == '-' && a[1] != '\0') {
            if (a[1] == '-' && a[2] == '\0') {
                end_of_opts = true;
                continue;
            }
            if (a[1] != '-') {
                for (size_t j = 1; a[j] != '\0'; j++) {
                    char c = a[j];
                    if (c == 'f') {
                        opts.force++;
                    } else if (c == 'd') {
                        opts.detach = true;
                    } else if (c == 'q') {
                        opts.quiet = true;
                    } else if (c == 'b' || c == 'B') {
                        bmask |= c == 'B' ? 2u : 1u;
                        opts.force_branch = c == 'B';
                        if (a[j + 1] != '\0') {
                            opts.new_branch = a + j + 1;
                        } else if (++i < argc) {
                            opts.new_branch = argv[i];
                        } else {
                            fprintf(stderr, "error: switch '%c' requires a value\n", c);
                            return 129;
                        }
                        break;
                    } else {
                    delegate_flag:
                        return delegate_cli_add(argc, argv, i + 1, opts.require_cow, opts.json_output, "flag_delegated");
                    }
                }
                continue;
            }
            static const char *const k_bool_names[12] = {
                "force", "detach", "quiet", "lock", "orphan", "require-cow", "json",
                "checkout", "track", "guess-remote", "relative-paths", "include"
            };
            static const uint8_t k_val_off[11] = {
                (uint8_t)offsetof(cleft_add_opts, detach),
                (uint8_t)offsetof(cleft_add_opts, quiet),
                (uint8_t)offsetof(cleft_add_opts, lock),
                (uint8_t)offsetof(cleft_add_opts, orphan),
                (uint8_t)offsetof(cleft_add_opts, require_cow),
                (uint8_t)offsetof(cleft_add_opts, json_output),
                (uint8_t)offsetof(cleft_add_opts, no_checkout),
                (uint8_t)offsetof(cleft_add_opts, track_value),
                (uint8_t)offsetof(cleft_add_opts, guess_remote_value),
                (uint8_t)offsetof(cleft_add_opts, relative_paths_value),
                (uint8_t)offsetof(cleft_add_opts, include_ignored)
            };
            _Static_assert(offsetof(cleft_add_opts, track_explicit) + 1 == offsetof(cleft_add_opts, track_value), "layout");
            _Static_assert(offsetof(cleft_add_opts, guess_remote_explicit) + 1 == offsetof(cleft_add_opts, guess_remote_value), "layout");
            _Static_assert(offsetof(cleft_add_opts, relative_paths_explicit) + 1 == offsetof(cleft_add_opts, relative_paths_value), "layout");
            _Static_assert(offsetof(cleft_add_opts, include_explicit) + 1 == offsetof(cleft_add_opts, include_ignored), "layout");
            bool neg = strncmp(a + 2, "no-", 3) == 0;
            int bi = cleft_str_index(a + (neg ? 5 : 2), k_bool_names, 12, false);
            if (bi >= 0 && (!neg || bi >= 7)) {
                if (bi == 0) {
                    opts.force++;
                } else {
                    bool *slot = (bool *)((char *)&opts + k_val_off[bi - 1]);
                    *slot = bi == 7 ? neg : !neg;
                    if (bi >= 8) {
                        slot[-1] = true;
                    }
                }
                continue;
            }
            static const char *const k_val_opts[3] = {"--reason", "--verify", "--index-version"};
            bool matched = false;
            for (int k = 0; k < 3; k++) {
                size_t nlen = strlen(k_val_opts[k]);
                if (strncmp(a, k_val_opts[k], nlen) != 0 || (a[nlen] != '=' && a[nlen] != '\0')) {
                    continue;
                }
                const char *v = a[nlen] == '=' ? a + nlen + 1 : (++i < argc ? argv[i] : NULL);
                if (v == NULL) {
                    fprintf(stderr, "error: option '%s' requires a value\n", k_val_opts[k]);
                    return 129;
                }
                if (k == 0) {
                    opts.lock_reason = v;
                } else if (k == 1) {
                    static const char *const k_vm[2] = {"stat", "hash"};
                    int vm = cleft_str_index(v, k_vm, 2, false);
                    if (vm < 0) {
                        fprintf(stderr, "error: unknown --verify mode '%s'\n", v);
                        return 129;
                    }
                    opts.verify_mode = (cleft_verify_mode)vm;
                } else {
                    int iv = (int)strtol(v, NULL, 10);
                    if (iv < 2 || iv > 4) {
                        fprintf(stderr, "error: --index-version must be 2, 3, or 4\n");
                        return 129;
                    }
                    opts.index_version_override = iv;
                }
                matched = true;
                break;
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

    const char *fatal_msg = NULL;
    if (bmask == 3u || (opts.detach && opts.new_branch != NULL)) {
        fatal_msg = "options '-b', '-B', and '--detach' cannot be used together";
    } else if (opts.lock_reason != NULL && !opts.lock) {
        fatal_msg = "the option '--reason' requires '--lock'";
    }
    if (fatal_msg != NULL) {
        cleft_dedupe_emit_error(false, fatal_msg);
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
        const char *dir = argv[argi] + 2;
        if (*dir == '\0') {
            if (++argi >= argc) {
                fprintf(stderr, "No directory given for -C.\n");
                return 129;
            }
            dir = argv[argi];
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
        const char *pos_arg = NULL;
        const char *bad_arg = NULL;
        bool end_opts = false;
        bool want_help = false;
        static const char *const k_df[6] = {"--apply", "--json", "-q", "--quiet", "-h", "--help"};
        for (int i = 2; i < argc; i++) {
            const char *arg = argv[i];
            if (!end_opts) {
                if (ci == 9 && strcmp(arg, "--") == 0) {
                    end_opts = true;
                    continue;
                }
                int di = cleft_str_index(arg, k_df, 6, false);
                if (di >= 4) {
                    want_help = true;
                    continue;
                }
                if (ci == 7 && di == 0) {
                    opts.apply = true;
                    continue;
                }
                if (di == 1) {
                    opts.json_output = true;
                    continue;
                }
                if (ci == 7 && di >= 2) {
                    opts.quiet = true;
                    continue;
                }
                if (ci == 9 && arg[0] == '-' && arg[1] != '\0') {
                    if (bad_arg == NULL) {
                        bad_arg = arg;
                    }
                    continue;
                }
            }
            if (ci == 9 && pos_arg == NULL) {
                pos_arg = arg;
            } else if (bad_arg == NULL) {
                bad_arg = arg;
            }
        }
        if (want_help) {
            print_usage();
            return 0;
        }
        if (bad_arg != NULL) {
            char msg[256];
            snprintf(msg, sizeof(msg), "unknown option '%s' for 'cleft %s'", bad_arg, k_cmds[ci]);
            cleft_dedupe_emit_error(opts.json_output, msg);
            return 128;
        }
        if (ci == 7) {
            return cleft_cmd_dedupe(&opts);
        }
        if (ci == 8) {
            return cleft_cmd_doctor(opts.json_output);
        }
        if (pos_arg == NULL) {
            fprintf(stderr, "usage: cleft include [--json] <path>\n");
            return 1;
        }
        return cleft_cmd_include(pos_arg, opts.json_output);
    }
    cleft_exec_git_worktree(argc, argv);
    return 127;
}
