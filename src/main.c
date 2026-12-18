#ifdef __linux__
#define _GNU_SOURCE
#else
#include <mach-o/dyld.h>
#endif
#include "source.h"
#include "util.h"
#include "dedupe.h"
#include "gc.h"
#include "worktree.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__clang__)
#define SOURCE_MAIN_COLD __attribute__((minsize))
#define SOURCE_MAIN_AI __attribute__((always_inline, minsize)) inline
#else
#define SOURCE_MAIN_COLD
#define SOURCE_MAIN_AI inline __attribute__((cold))
#endif

static SOURCE_MAIN_COLD void print_usage(void) {
    puts(
        "Run Arcadia Source as 'src' or 'arcadia source'. Bash and zsh have a 'source' builtin.\n"
        "usage: src [-C <dir>] <cmd> [args]\n"
        "add|list|lock|unlock|move|remove|repair|prune|fetch|switch|status|diff|include|doctor|dedupe|gc|attic\n"
        "add: --verify=stat|hash --[no-]include --require-cow --index-version=2|3|4 --json\n"
        "dedupe: --apply --json -q\n"
        "gc: -n --dry-run --older-than <dur> --attic --json | attic: list|restore|drop"
    );
}

static SOURCE_MAIN_COLD int err_rc(bool json_out, const char *msg, int rc) {
    source_dedupe_emit_error(json_out, msg);
    return rc;
}

static SOURCE_MAIN_AI bool opt_val(
    const char *a,
    const char *name,
    int argc,
    char **argv,
    int *ip,
    const char **out
) {
    while (*name != '\0') {
        if (*a++ != *name++) {
            return false;
        }
    }
    if (*a == '=') {
        *out = a + 1;
        return true;
    }
    if (*a != '\0') {
        return false;
    }
    *out = ++(*ip) < argc ? argv[*ip] : NULL;
    return true;
}

static SOURCE_MAIN_AI int delegate_cli_add(const source_add_opts *o, int scan_start, const char *reason) {
    static const char *const k_scan[3] = {"--", "--require-cow", "--json"};
    bool require_cow = o->require_cow;
    bool json_out = o->json_output;
    for (int i = scan_start; i < o->orig_argc; i++) {
        int si = source_str_index(o->orig_argv[i], k_scan, 3, false);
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
        return source_refuse_require_cow(json_out, reason);
    }
    source_exec_git_worktree(o->orig_argc, o->orig_argv);
}

static SOURCE_MAIN_COLD int parse_and_run_add(int argc, char **argv) {
    source_add_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.orig_argc = argc;
    opts.orig_argv = argv;

    bool end_of_opts = false;
    unsigned bmask = 0;
    const char *bad_opt = NULL;

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        bad_opt = a;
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
                        opts.new_branch = a[j + 1] != '\0' ? a + j + 1 : (++i < argc ? argv[i] : NULL);
                        if (opts.new_branch == NULL) {
                            goto bad129;
                        }
                        break;
                    } else {
                    delegate_flag:
                        return delegate_cli_add(&opts, i + 1, "flag_delegated");
                    }
                }
                continue;
            }
            static const char *const k_bool_names[12] = {
                "force", "detach", "quiet", "lock", "orphan", "require-cow", "json",
                "checkout", "track", "guess-remote", "relative-paths", "include"
            };
            static const uint8_t k_val_off[11] = {
                (uint8_t)offsetof(source_add_opts, detach),
                (uint8_t)offsetof(source_add_opts, quiet),
                (uint8_t)offsetof(source_add_opts, lock),
                (uint8_t)offsetof(source_add_opts, orphan),
                (uint8_t)offsetof(source_add_opts, require_cow),
                (uint8_t)offsetof(source_add_opts, json_output),
                (uint8_t)offsetof(source_add_opts, no_checkout),
                (uint8_t)offsetof(source_add_opts, tracking_explicit),
                (uint8_t)offsetof(source_add_opts, tracking_explicit),
                (uint8_t)offsetof(source_add_opts, relative_paths_value),
                (uint8_t)offsetof(source_add_opts, include_ignored)
            };
            _Static_assert(offsetof(source_add_opts, relative_paths_explicit) + 1 == offsetof(source_add_opts, relative_paths_value), "layout");
            _Static_assert(offsetof(source_add_opts, include_explicit) + 1 == offsetof(source_add_opts, include_ignored), "layout");
            bool neg = strncmp(a + 2, "no-", 3) == 0;
            int bi = source_str_index(a + (neg ? 5 : 2), k_bool_names, 12, false);
            if (bi >= 0 && (!neg || bi >= 7)) {
                if (bi == 0) {
                    opts.force++;
                } else {
                    bool *slot = (bool *)((char *)&opts + k_val_off[bi - 1]);
                    *slot = bi == 7 ? neg : bi == 8 || bi == 9 || !neg;
                    if (bi >= 10) {
                        slot[-1] = true;
                    }
                }
                continue;
            }
            static const char *const k_val_opts[3] = {"--reason", "--verify", "--index-version"};
            for (int k = 0;; k++) {
                if (k == 3) {
                    goto delegate_flag;
                }
                const char *v = NULL;
                if (!opt_val(a, k_val_opts[k], argc, argv, &i, &v)) {
                    continue;
                }
                if (v == NULL) {
                    goto bad129;
                }
                if (k == 0) {
                    opts.lock_reason = v;
                } else if (k == 1) {
                    static const char *const k_vm[2] = {"stat", "hash"};
                    int vm = source_str_index(v, k_vm, 2, false);
                    if (vm < 0) {
                            goto bad129;
                    }
                    opts.verify_mode = (source_verify_mode)vm;
                } else {
                    if ((unsigned)(v[0] - '2') > 2u || v[1] != '\0') {
                            goto bad129;
                    }
                    opts.index_version_override = v[0] - '0';
                }
                break;
            }
            continue;
        }
        if (opts.dest_path == NULL) {
            opts.dest_path = a;
        } else if (opts.commit_ish == NULL) {
            opts.commit_ish = a;
        } else {
            goto delegate_flag;
        }
    }

    const char *emsg = (bmask == 3u || (opts.detach && opts.new_branch != NULL))
        ? "options '-b', '-B', and '--detach' cannot be used together"
        : (opts.lock_reason != NULL && !opts.lock ? "the option '--reason' requires '--lock'" : NULL);
    if (emsg != NULL) {
        return err_rc(false, emsg, 128);
    }
    if (opts.dest_path == NULL) {
        return delegate_cli_add(&opts, argc, "missing_path");
    }
    return source_cmd_add(&opts);
bad129: {
    static char eb[256];
    snprintf(eb, sizeof(eb), "invalid value for '%s'", bad_opt);
    return err_rc(false, eb, 129);
}
}

SOURCE_MAIN_COLD int main(int argc, char **argv) {
    for (int fd = 0; fd < 3; fd++) {
        if (fcntl(fd, F_GETFD) < 0 && open("/dev/null", O_RDWR) != fd) {
            return 128;
        }
    }
    int cmd = 1;
    while (cmd < argc && !strncmp(argv[cmd], "-C", 2)) {
        cmd += argv[cmd][2] ? 1 : 2;
    }
    if (cmd < argc && (!strcmp(argv[cmd], "fetch") || !strcmp(argv[cmd], "switch") || !strcmp(argv[cmd], "status") || !strcmp(argv[cmd], "diff"))) {
        char path[SOURCE_PATH_MAX];
#ifdef __APPLE__
        uint32_t size = sizeof(path);
        char raw[SOURCE_PATH_MAX];
        if (_NSGetExecutablePath(raw, &size) || !realpath(raw, path)) return 1;
#else
        if (!realpath("/proc/self/exe", path)) return 1;
#endif
        char *base = strrchr(path, '/') + 1;
        if ((size_t)(base - path) + sizeof("../libexec/source/src-sync") > sizeof(path)) return 1;
        strcpy(base, "src-sync");
        execv(path, argv);
        strcpy(base, "../libexec/source/src-sync");
        execv(path, argv);
        return err_rc(false, "cannot execute src-sync", 1);
    }
    int argi = 1;
    while (argi < argc && argv[argi][0] == '-' && argv[argi][1] == 'C') {
        const char *dir = argv[argi][2] != '\0' ? argv[argi] + 2 : (++argi < argc ? argv[argi] : NULL);
        if (dir == NULL) {
            return err_rc(false, "No directory given for -C.", 129);
        }
        argi++;
        if (dir[0] != '\0' && chdir(dir) != 0) {
            return err_rc(false, strerror(errno), 128);
        }
    }
    if (argi >= argc) {
        print_usage();
        return 1;
    }
    argv[argi - 1] = argv[0];
    argv += argi - 1;
    argc -= argi - 1;

    static const char *const k_cmds[12] = {
        "-h", "--help", "help", "-V", "--version", "version", "add", "dedupe", "doctor", "include", "gc", "attic"
    };
    int ci = source_str_index(argv[1], k_cmds, 12, false);
    if (ci < 0) {
        if (strcmp(argv[1], "prune") == 0) {
            bool dry = false;
            bool verbose = false;
            const char *expire = "1.hour.ago";
            int i = 2;
            for (; i < argc; i++) {
                const char *a = argv[i];
                if (strcmp(a, "--dry-run") == 0) {
                    dry = true;
                } else if (strcmp(a, "--verbose") == 0) {
                    verbose = true;
                } else if (a[0] == '-' && a[1] && !a[1 + strspn(a + 1, "nv")]) {
                    dry |= strchr(a, 'n') != NULL;
                    verbose |= strchr(a, 'v') != NULL;
                } else if (!opt_val(a, "--expire", argc, argv, &i, &expire) || !expire) {
                    break;
                }
            }
            if (i == argc && expire != NULL) {
                return source_cmd_prune(argv, dry, verbose, expire);
            }
        }
        source_exec_git_worktree(argc, argv);
    }
    if (ci < 6) {
        if (ci < 3) {
            print_usage();
        } else {
            puts("src " SOURCE_VERSION);
        }
        return 0;
    }
    if (ci == 6) {
        return parse_and_run_add(argc, argv);
    }

    uint64_t older_than = 86400ULL;
    const char *pos[2] = {NULL, NULL};
    int npos = 0;
    const char *bad = NULL;
    bool end_opts = false;
    uint16_t seen = 0;
    int start = 2;
    int sub = -1;
    int max_pos = ci == 9 ? 1 : 0;

    if (ci == 11) {
        if (argc < 3) {
            return err_rc(false, "missing attic subcommand", 128);
        }
        static const char *const k_sub[3] = {"list", "restore", "drop"};
        sub = source_str_index(argv[2], k_sub, 3, false);
        if (sub >= 0) {
            start = 3;
            max_pos = sub ? 3 - sub : 0;
        } else {
            bad = argv[2];
        }
    }

    static const char *const k_df[9] = {
        "--json", "-h", "--help", "--apply", "-q", "--quiet", "--dry-run", "-n", "--attic"
    };

    for (int i = start; i < argc; i++) {
        const char *a = argv[i];
        if (!end_opts) {
            if (max_pos > 0 && strcmp(a, "--") == 0) {
                end_opts = true;
                continue;
            }
            int di = source_str_index(a, k_df, 9, false);
            if (di >= 0 && (di < 3 || (di < 6 ? ci == 7 : ci == 10))) {
                seen |= (uint16_t)(1u << (unsigned)di);
                continue;
            }
            const char *v = NULL;
            if (ci == 10 && opt_val(a, "--older-than", argc, argv, &i, &v)) {
                if (v == NULL || source_parse_duration(v, &older_than) != SOURCE_OK) {
                    if (v != NULL) {
                        a = v;
                    }
                    goto bad_opt;
                }
                continue;
            }
            if (a[0] == '-' && a[1] != '\0') {
                goto bad_opt;
            }
        }
        if (npos < max_pos) {
            pos[npos++] = a;
            continue;
        }
    bad_opt:
        if (bad == NULL) {
            bad = a;
        }
    }

    if ((seen & 6u) != 0u) {
        print_usage();
        return 0;
    }
    bool json_out = (seen & 1u) != 0u;
    if (bad != NULL) {
        static char eb[256];
        snprintf(eb, sizeof(eb), "unknown option '%s' for 'src %s'", bad, k_cmds[ci]);
        return err_rc(json_out, eb, 128);
    }
    if (ci == 7) {
        source_dedupe_opts dopts = {(seen & 8u) != 0u, json_out, (seen & 0x30u) != 0u};
        return source_cmd_dedupe(&dopts);
    }
    if (ci == 8) {
        return source_cmd_doctor(json_out);
    }
    if (ci == 9) {
        return pos[0] == NULL ? err_rc(json_out, "usage: src include [--json] <path>", 1) : source_cmd_include(pos[0], json_out);
    }
    if (ci == 10) {
        source_gc_opts gopts;
        gopts.dry_run = (seen & 0x0c0u) != 0u;
        gopts.attic = (seen & 0x100u) != 0u;
        gopts.json_output = json_out;
        gopts.older_than_seconds = older_than;
        return source_cmd_gc(&gopts);
    }
    if (sub > 0 && pos[0] == NULL) {
        return err_rc(json_out, "missing snapshot id", 128);
    }
    source_attic_opts aopts;
    aopts.action = (source_attic_action)sub;
    aopts.json_output = json_out;
    aopts.id = pos[0];
    aopts.dest_path = pos[1];
    return source_cmd_attic(&aopts);
}
