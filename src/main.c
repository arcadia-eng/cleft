#include "cleft.h"
#include "util.h"
#include "worktree.h"

#include <errno.h>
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

static bool is_passthrough_subcmd(const char *cmd) {
    return strcmp(cmd, "list") == 0 ||
           strcmp(cmd, "lock") == 0 ||
           strcmp(cmd, "unlock") == 0 ||
           strcmp(cmd, "move") == 0 ||
           strcmp(cmd, "remove") == 0 ||
           strcmp(cmd, "repair") == 0 ||
           strcmp(cmd, "prune") == 0;
}

static CLEFT_MAIN_COLD int refuse_require_cow_cli(bool json_out, const char *reason) {
    if (json_out) {
        cleft_buf j;
        cleft_buf_init(&j);
        (void)cleft_buf_append_str(&j, "{\"ok\":false,\"backend\":\"cleft\",\"exit_code\":128,\"fallback_reason\":");
        cleft_json_append_escaped(&j, reason);
        (void)cleft_buf_append_str(&j, ",\"error\":");
        char msg[320];
        snprintf(msg, sizeof(msg), "--require-cow: refusing fallback to git worktree add (%s)", reason);
        cleft_json_append_escaped(&j, msg);
        (void)cleft_buf_append_str(&j, "}\n");
        (void)fwrite(j.data, 1, j.len, stdout);
        cleft_buf_free(&j);
    } else {
        fprintf(stderr, "fatal: --require-cow: refusing fallback to git worktree add (%s)\n", reason);
    }
    return 128;
}

static void scan_remaining_cleft_flags(int argc, char **argv, int start, bool *require_cow, bool *json_out) {
    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            break;
        }
        if (strcmp(argv[i], "--require-cow") == 0) {
            *require_cow = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            *json_out = true;
        }
    }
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
                    scan_remaining_cleft_flags(argc, argv, i + 1, &opts.require_cow, &opts.json_output);
                    if (opts.require_cow) {
                        return refuse_require_cow_cli(opts.json_output, "flag_delegated");
                    }
                    cleft_exec_git_worktree(argc, argv);
                }
                i = next_i;
                continue;
            }
            if (strcmp(a, "--force") == 0) {
                opts.force++;
            } else if (strcmp(a, "--detach") == 0) {
                opts.detach = true;
            } else if (strcmp(a, "--quiet") == 0) {
                opts.quiet = true;
            } else if (strcmp(a, "--checkout") == 0) {
                opts.no_checkout = false;
            } else if (strcmp(a, "--no-checkout") == 0) {
                opts.no_checkout = true;
            } else if (strcmp(a, "--lock") == 0) {
                opts.lock = true;
            } else if (strcmp(a, "--orphan") == 0) {
                opts.orphan = true;
            } else if (strcmp(a, "--track") == 0) {
                opts.track_explicit = true;
                opts.track_value = true;
            } else if (strcmp(a, "--no-track") == 0) {
                opts.track_explicit = true;
                opts.track_value = false;
            } else if (strcmp(a, "--guess-remote") == 0) {
                opts.guess_remote_explicit = true;
                opts.guess_remote_value = true;
            } else if (strcmp(a, "--no-guess-remote") == 0) {
                opts.guess_remote_explicit = true;
                opts.guess_remote_value = false;
            } else if (strcmp(a, "--relative-paths") == 0) {
                opts.relative_paths_explicit = true;
                opts.relative_paths_value = true;
            } else if (strcmp(a, "--no-relative-paths") == 0) {
                opts.relative_paths_explicit = true;
                opts.relative_paths_value = false;
            } else if (strcmp(a, "--include") == 0) {
                opts.include_explicit = true;
                opts.include_ignored = true;
            } else if (strcmp(a, "--no-include") == 0) {
                opts.include_explicit = true;
                opts.include_ignored = false;
            } else if (strcmp(a, "--require-cow") == 0) {
                opts.require_cow = true;
            } else if (strcmp(a, "--json") == 0) {
                opts.json_output = true;
            } else if (strcmp(a, "--reason") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "error: option '--reason' requires a value\n");
                    return 129;
                }
                opts.lock_reason = argv[++i];
            } else if (strncmp(a, "--reason=", 9) == 0) {
                opts.lock_reason = a + 9;
            } else if (strcmp(a, "--verify") == 0 || strncmp(a, "--verify=", 9) == 0) {
                const char *v = a[8] == '=' ? a + 9 : (i + 1 < argc ? argv[++i] : NULL);
                if (v == NULL) {
                    fprintf(stderr, "error: option '--verify' requires a value\n");
                    return 129;
                }
                if (strcmp(v, "hash") == 0) {
                    opts.verify_mode = CLEFT_VERIFY_HASH;
                } else if (strcmp(v, "stat") == 0) {
                    opts.verify_mode = CLEFT_VERIFY_STAT;
                } else {
                    fprintf(stderr, "error: unknown --verify mode '%s'\n", v);
                    return 129;
                }
            } else if (strcmp(a, "--index-version") == 0 || strncmp(a, "--index-version=", 16) == 0) {
                const char *v = a[15] == '=' ? a + 16 : (i + 1 < argc ? argv[++i] : NULL);
                if (v == NULL) {
                    fprintf(stderr, "error: option '--index-version' requires a value\n");
                    return 129;
                }
                int iv = atoi(v);
                if (iv < 2 || iv > 4) {
                    fprintf(stderr, "error: --index-version must be 2, 3, or 4\n");
                    return 129;
                }
                opts.index_version_override = iv;
            } else {
                scan_remaining_cleft_flags(argc, argv, i + 1, &opts.require_cow, &opts.json_output);
                if (opts.require_cow) {
                    return refuse_require_cow_cli(opts.json_output, "flag_delegated");
                }
                cleft_exec_git_worktree(argc, argv);
            }
            continue;
        }
        if (pos_count == 0) {
            opts.dest_path = a;
        } else if (pos_count == 1) {
            opts.commit_ish = a;
        } else {
            scan_remaining_cleft_flags(argc, argv, i + 1, &opts.require_cow, &opts.json_output);
            if (opts.require_cow) {
                return refuse_require_cow_cli(opts.json_output, "flag_delegated");
            }
            cleft_exec_git_worktree(argc, argv);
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
        if (opts.require_cow) {
            return refuse_require_cow_cli(opts.json_output, "missing_path");
        }
        cleft_exec_git_worktree(argc, argv);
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
    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "help") == 0) {
        print_usage();
        return 0;
    }
    if (strcmp(cmd, "-V") == 0 || strcmp(cmd, "--version") == 0 || strcmp(cmd, "version") == 0) {
        printf("cleft %s\n", CLEFT_VERSION);
        return 0;
    }
    if (strcmp(cmd, "add") == 0) {
        return parse_and_run_add(argc, argv);
    }
    if (is_passthrough_subcmd(cmd)) {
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
