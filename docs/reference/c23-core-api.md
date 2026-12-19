# C23 core API

Arcadia Source defines its shared types in `src/source.h`. The [Git and clone APIs](c23-git-and-cow-api.md) and [command APIs](c23-commands-and-sync-api.md) use the same types.
Unless an entry gives a different convention, an integer operation returns `SOURCE_OK` or a negative `source_err`.
Lengths count bytes. Reserve space for the final NUL in string outputs.

## Shared types in source.h

`src --version` prints `src`, a space and `SOURCE_VERSION`. `SOURCE_PATH_MAX` sets the path buffer size to 4096 bytes.
`source_hash_alg` selects `SOURCE_HASH_SHA1` with value 1 or `SOURCE_HASH_SHA256` with value 2.
`source_oid` stores a `bytes` array and a one-byte `len`.
`SOURCE_OID_SHA1_RAWSZ` is 20 and `SOURCE_OID_SHA256_RAWSZ` is 32.
`SOURCE_OID_MAX_RAWSZ` is 32 and `SOURCE_OID_MAX_HEXSZ` is 64.

- `static inline size_t source_oid_rawsz(source_hash_alg alg)` Return the raw digest size for the algorithm.
- `static inline size_t source_oid_hexsz(source_hash_alg alg)` Return twice the raw size, without the final NUL.

### Error values

| `source_err` | Value | Meaning |
| --- | ---: | --- |
| `SOURCE_OK` | 0 | The operation succeeded. |
| `SOURCE_ERR_GENERIC` | -1 | An operation failed without a more specific code. |
| `SOURCE_ERR_NOMEM` | -2 | An allocation failed or its size overflowed. |
| `SOURCE_ERR_IO` | -3 | An input or output operation failed. |
| `SOURCE_ERR_FORMAT` | -4 | Input had an invalid format or size. |
| `SOURCE_ERR_NOTFOUND` | -5 | Source did not find the requested item. |
| `SOURCE_ERR_UNSUPPORTED` | -6 | Source cannot handle this format or feature. |
| `SOURCE_ERR_EXISTS` | -7 | A path or ref conflicts with the request. |
| `SOURCE_ERR_FALLBACK` | -8 | The caller should select another implementation. |
| `SOURCE_ERR_SIGNAL` | -9 | A signal interrupted the operation. |

### Checkout options and counters

Zero-initialize `source_add_opts`. Keep its strings and original argument array alive through the command.
See [add](cli-worktrees.md#add) for the corresponding options.

| Members | Use |
| --- | --- |
| `dest_path`, `commit_ish`, `new_branch` | Destination, optional revision and optional new branch name. |
| `force`, `force_branch`, `detach` | Count force flags, allow a branch reset or request a detached checkout. |
| `no_checkout`, `orphan`, `tracking_explicit` | Select Git for an unpopulated checkout, unborn branch or explicit tracking or guessing option. |
| `lock`, `lock_reason` | Retain a lock with an optional reason. |
| `relative_paths_explicit`, `relative_paths_value` | Override the administrative link setting only when explicit. |
| `include_explicit`, `include_ignored` | Override automatic inclusion only when explicit. |
| `require_cow`, `index_version_override` | Refuse delegation or select an index version. Zero leaves the version to configuration. |
| `verify_mode` | `source_verify_mode` selects `SOURCE_VERIFY_STAT` at 0 or `SOURCE_VERIFY_HASH` at 1. |
| `quiet`, `json_output`, `orig_argc`, `orig_argv` | Select output and retain the original command for Git. |

`source_stats` holds 64-bit counts. `cloned_files` and `dir_cloned_subtrees` count file and directory clones.
`oid_donor_matches` counts matches by object ID. `dedup_cloned_files` counts clones within the destination.
`materialized_files`, `symlink_files`, `gitlink_entries` and `zero_byte_files` describe checkout results.
`attr_fallback_files`, `skipped_sparse_files` and `included_entries` count attribute work, sparse omissions and ignored additions.
The doubles `ms_preflight`, `ms_plan`, `ms_register`, `ms_materialize`, `ms_index` and `ms_total` measure milliseconds.
`fallback_reason` holds up to 256 bytes including the terminator.

## Buffers and allocation in util.h

`source_buf` owns `data`. Its `len` excludes the trailing NUL and `cap` counts allocated bytes.
An append can move the allocation. Read binary data by length.
The signatures below show the fixed parameters of the variadic formatter.

- `void source_buf_free(source_buf *b)` Release the allocation and initialize the buffer again.
- `void source_buf_reset(source_buf *b)` Clear the contents and keep the capacity.
- `int source_buf_reserve(source_buf *b, size_t add)` Reserve room for additional bytes and a NUL.
- `int source_buf_append(source_buf *b, const void *data, size_t len)` Append an exact byte count and preserve embedded zeros.
- `int source_buf_append_str(source_buf *b, const char *s)` Append a string without counting its terminator.
- `int source_buf_append_ch(source_buf *b, char c)` Append one byte.
- `int source_buf_vappendf(source_buf *b, const char *fmt, va_list ap)` Format a `va_list` with `vsnprintf` and append the result.
- `int source_buf_appendf(source_buf *b, const char *fmt)` This variadic function accepts arguments after `fmt` and appends the formatted text.
`source_arena` keeps a `head` pointer and `default_block_size`.
Each `source_arena_block` links to `next` and tracks `used` and `cap` for its flexible `data` array.
Free the whole arena rather than individual allocations.

Initialize an empty arena with a positive `default_block_size` in bytes.
- `void source_arena_free(source_arena *a)` Release every block and clear the head.
- `void *source_arena_alloc(source_arena *a, size_t size, size_t align)` Request a positive byte count and a power of two for alignment. Allocation failure returns null.
- `char *source_arena_strndup(source_arena *a, const char *s, size_t len)` Copy exactly `len` bytes into the arena and add a NUL.
- `bool source_vec_grow(void **ptr, size_t *cap, size_t need, size_t elem_sz, size_t init_cap)` Grow a heap array to at least `need` elements. Return false on overflow or allocation failure.
- `char *source_strdup_n(const char *s, size_t len)` Allocate a terminated copy of `len` bytes. Release it with `free`.

## Byte order and object IDs in util.h

Supply at least 2, 4 or 8 bytes for the corresponding integer operation.

- `uint16_t source_get_be16(const uint8_t *p)` Read a big-endian 16-bit integer.
- `uint32_t source_get_be32(const uint8_t *p)` Read a big-endian 32-bit integer.
- `uint64_t source_get_be64(const uint8_t *p)` Read a big-endian 64-bit integer.
- `void source_put_be16(uint8_t *p, uint16_t v)` Write a big-endian 16-bit integer.
- `void source_put_be32(uint8_t *p, uint32_t v)` Write a big-endian 32-bit integer.
- `void source_put_be64(uint8_t *p, uint64_t v)` Write a big-endian 64-bit integer.
- `void source_oid_to_hex(const source_oid *oid, char *out)` Write lowercase hexadecimal digits and a NUL.
- `int source_oid_from_hex(const char *hex, size_t hex_len, source_hash_alg alg, source_oid *out)` Validate the exact algorithm length and digits. Pass a null output to validate only.
- `bool source_oid_eq(const source_oid *a, const source_oid *b)` Compare lengths and active bytes for equality.
- `bool source_oid_is_zero(const source_oid *oid)` Test whether every active byte is zero.
- `int source_oid_cmp(const source_oid *a, const source_oid *b)` Compare lengths first and then bytes. The sign gives the order.
- `void source_oid_zero_hex(source_hash_alg alg, char *out)` Write a terminated string of zero digits at the algorithm's full width.

## Process and Git helpers in util.h

- `double source_now_ms(void)` Return monotonic time in milliseconds.
- `void source_bump_nofile(void)` Try to raise the soft file descriptor limit to 16384 within the hard limit.
- `int source_cpu_count(void)` Count online processors. Return at most 128 and use 4 if the query fails.
Pass a null-terminated argument array without the `git` executable to the returning Git helpers.
A null working directory keeps the current directory. Use initialized buffers for capture.

- `int source_error(bool json_output, const char *err_msg, int code)` Print a fatal error or a JSON error object and return the supplied exit code.
- `int source_run_git(const char *cwd, const char *const *argv, source_buf *stdout_buf, source_buf *stderr_buf, const void *stdin_data, size_t stdin_len)` Run Git with optional input and output buffers. Return its status, 128 plus a signal number or -1 on a local failure.
- `[[noreturn]] void source_exec_git_worktree(int argc, char **argv)` Replace the process with `git worktree` and the arguments after the program name. Exit 127 if execution fails.
- `int source_run_git_capture(const char *cwd, const char *const *argv, bool silence_err, source_buf *out)` Capture stdout and optionally suppress stderr. Return the Git runner's status.
- `bool source_run_git_trimmed(const char *cwd, const char *const *argv, bool silence_err, source_buf *out)` Reset the buffer, capture stdout and trim it. Return true only for success with nonempty text.
- `bool source_read_head_symref(const char *git_dir, char *short_out, size_t short_sz, char *full_out, size_t full_sz)` Read the full symbolic target and local branch name. Success requires a short name that fits the supplied buffer.
- `int source_scan_packed_refs(const char *common_dir, const char *refname, int mode, int alg, source_oid *oid_out)` Use mode 0 for an exact ID, 1 for a file and directory conflict, or another mode for a prefix. Algorithm 0 infers the width.

## Paths in util.h

- `bool source_path_is_safe(const char *path, size_t len)` Reject empty, absolute or oversized paths, embedded NULs, empty components, `.`, `..` and any case of `.git`.
- `size_t source_path_trim_len(const char *s)` Count bytes without trailing slashes. Preserve the root slash.
- `int source_path_join(char *out, size_t out_sz, const char *a, const char *b)` Join two components with one separator. Strip leading slashes on the second component.
- `char *source_path_join_alloc(const char *a, const char *b)` Allocate a joined path. Free the result after use.
- `int source_path_dirname(const char *path, char *out, size_t out_sz)` Write the parent directory. The input and output can share storage.
- `int source_path_realpath(const char *path, char *out, size_t out_sz)` Resolve an existing path and check the output capacity.
- `void source_canonicalize_path_best(const char *path, char *out, size_t out_sz)` Resolve the longest available prefix and retain the remaining path when possible.
- `int source_path_make_abs(const char *path, char *out, size_t out_sz)` Prepend the current directory to relative input without requiring the destination to exist.
- `bool source_path_is_within(const char *root_abs, const char *candidate_abs)` Test equality or containment at a slash boundary. Supply absolute paths.
- `bool source_symlink_within_root(const char *root_real, const char *rel_path, const char *link_target)` Check the normalized link target and its resolved path or existing ancestor against the real root.
- `bool source_gitignore_match_path(const char *pattern, const char *rel_path, bool anchored, bool is_dir, bool dir_only)` Match an anchored relative path or an unanchored basename. Enforce directory-only rules.
- `bool source_gitignore_prefix_could_match(const char *pattern, const char *dir_rel, bool anchored)` Test whether an anchored pattern can match below a directory. Unanchored patterns always pass.
- `bool source_resolve_tilde_path(const char *raw_path, const char *base_dir, bool require_home, char *out, size_t out_sz)` Expand `~` or `~/` with `HOME` and resolve relative names against the base. Set `require_home` to reject missing home information.
- `bool source_repo_env(void)` Check whether the environment sets `GIT_DIR`, `GIT_COMMON_DIR` or `GIT_WORK_TREE`, including empty values.
- `const char *source_getenv_nonempty(const char *name)` Borrow the environment value or return null for missing or empty values.
- `int source_str_index(const char *s, const char *const *list, size_t n, bool icase)` Return the first matching array index or -1. Set `icase` to ignore ASCII case.
- `bool source_path_join_rel(const char *base_dir, const char *rel, char *out, size_t out_sz)` Keep an absolute second path or join a relative one to the base.
- `bool source_path_is_abs_or_tilde(const char *p)` Recognize an absolute path, `~` or a `~/` prefix.
- `bool source_xdg_git_path(const char *name, char *out, size_t out_sz)` Build a Git path under `XDG_CONFIG_HOME/git` or `HOME/.config/git`.
- `bool source_is_dot_dir(const char *name)` Recognize the two directory entries `.` and `..`.
- `DIR *source_opendir_joined(const char *dir, const char *name, char *path_out, size_t path_sz)` Open the joined path and optionally return the path string.
- `const char *source_readdir_joined(DIR *d, const char *dir, char *path_out, size_t path_sz)` Skip dot entries and paths that do not fit. Copy the borrowed name before the next read.
- `const char *source_strip_key_prefix(const char *s, const char *prefix)` Skip a matching prefix and following spaces or tabs. Return null on a mismatch.
- `bool source_read_symref_joined(const char *dir, const char *name, char *out, size_t out_sz)` Read a nonempty `ref:` target. A null output requests only the test.
- `bool source_resolve_admin_wt_root(const char *admin, unsigned flags, char *wt_root, size_t wt_sz)` Read the administrative `gitdir` and return its parent. Bits 1 and 4 request real paths for relative and absolute links. Bit 2 requires the target entry. Bit 8 rejects an `initializing` lock.
- `bool source_path_step_parent(char *buf, size_t sz)` Replace the path with its parent and report whether the length changed.

## File operations in util.h

Close directory streams with `closedir`. Release mapped files with `munmap` and allocated reads with `free`.

- `int source_mkdir_p(const char *path, mode_t mode)` Create missing directories with the supplied mode, subject to the process mask.
- `DIR *source_opendir_at(int parent_fd, const char *name)` Open a directory relative to a descriptor without following a final symlink.
- `int source_empty_dir(DIR *d)` Recursively delete remaining entries in an open directory. Keep the directory and stream.
- `int source_rm_rf(const char *path)` Remove the named file, link or directory tree.
- `int source_write_file_dotlock(const char *path, const void *data, size_t len, mode_t mode)` Use the destination name with a `.lock` suffix for the exclusive write.
- `int source_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode)` Use a process-specific temporary name and rename it over the destination.
- `int source_mmap_readonly(const char *path, size_t min_size, uint8_t **map_out, size_t *len_out, struct stat *st_out)` Map a file privately for reading after a minimum size check. Optionally return its stat data.
- `ssize_t source_read_prefix(const char *path, uint8_t *buf, size_t max_len)` Read up to the limit. Return the byte count or -1.
- `int source_read_entire_file(const char *path, uint8_t **out_data, size_t *out_len)` Allocate all bytes plus a final NUL. The returned length excludes that NUL.
- `int source_write_all(int fd, const void *data, size_t len)` Write all bytes and retry interrupted writes.
- `bool source_joined_stat(const char *dir, const char *name, struct stat *st_out, bool follow)` Check the joined path with `stat` or `lstat`. A null output discards the metadata.
- `int source_joined_unlink(const char *dir, const char *name)` Unlink a joined path. A missing file counts as success.
- `int source_read_joined_file(const char *dir, const char *name, uint8_t **out_data, size_t *out_len)` Join the path and read the complete file into allocated storage.
- `char *source_read_joined_trimmed_alloc(const char *dir, const char *name)` Return an allocated string without trailing whitespace or null on failure.

## Text and JSON in util.h

- `void source_json_append_escaped(source_buf *out, const char *s)` Append a quoted JSON string with escapes for controls, quotes and backslashes.
- `void source_json_append_kv(source_buf *out, const char *prefix, const char *val)` Append the supplied field prefix followed by an escaped string or JSON null.
- `void source_copy_cstr(char *dst, size_t dst_sz, const char *src)` Copy a string and truncate to leave a terminator when capacity permits.
- `void source_trim_ws_end(char *s)` Remove trailing spaces, tabs, carriage returns and newlines in place.
- `bool source_read_trimmed_file(const char *path, char *out, size_t out_sz)` Read a bounded prefix, terminate it and trim the end.
- `bool source_str_eq_ci(const char *a, const char *b)` Compare two strings without regard to ASCII case.
- `bool source_str_eq_ci_n(const char *a, size_t alen, const char *b)` Compare exactly `alen` bytes against the whole second string without regard to ASCII case.
- `bool source_str_prefix_ci(const char *s, const char *pref)` Test an ASCII case-insensitive prefix.
- `bool source_next_line(const uint8_t *raw, size_t len, size_t *pos_io, const uint8_t **line_out, size_t *line_len_out)` Advance the cursor and borrow one line without the line ending. Return false at the end.
- `int source_word_index_ci(const char *s, const char *words)` Find the zero-based index of a word without regard to ASCII case. End the list of null-terminated words with an empty word. Return -1 for no match.
- `int source_parse_git_bool(const char *v, bool allow_unit_suffix)` Return 1 or 0 for Git booleans or numbers and -1 for invalid text. Null means true. Empty text means false. Optionally allow a unit suffix.
- `bool source_lines_contain(const char *buf, size_t buf_len, const char *item, size_t item_len)` Look for an exact line in a newline-separated buffer.
- `void source_ascii_tolower_buf(char *s, size_t len)` Lowercase ASCII letters in place for the specified byte count.
- `void source_flush_buf_stdout(source_buf *b)` Write the contents to stdout and free the buffer.

### Pattern rules

`source_pattern_rule` owns `pat` and records `pat_len`.
`negated` marks an exclusion. `leading_slash` records the initial slash.
`anchored` selects whole-path matching and `dir_only` restricts the rule to directories.

- `int source_parse_pattern_rules(const uint8_t *raw, size_t len, unsigned flags, source_pattern_rule **rules_out, size_t *count_out, bool *has_empty_slash_out)` Parse lines into owned rules. Combine `SOURCE_RULE_SPARSE_MODE` with `SOURCE_RULE_IGNORE_CASE` as needed. The optional flag reports an empty slash pattern.
- `void source_free_pattern_rules(source_pattern_rule *rules, size_t count)` Free the patterns and their array.
- `bool source_has_complex_wildmatch(const char *p, size_t len, bool icase)` Detect complex escapes, slashes or bracket expressions that need other matching logic.

## Hashes in hash.h

`source_hash_ctx` holds `alg`, `detect_collision`, `collision_found`, eight `state` words and the byte count `total_len`.
`buf` holds a 64-byte block and `buf_len` records pending bytes.

- `void source_hash_init(source_hash_ctx *ctx, source_hash_alg alg, bool detect_collision)` Start a digest and select optional SHA-1 collision checks.
- `void source_hash_update(source_hash_ctx *ctx, const void *data, size_t len)` Feed another byte range into the digest.
- `int source_hash_final(source_hash_ctx *ctx, source_oid *out)` Finish the digest into an object ID. A detected collision returns `SOURCE_ERR_FORMAT`.
- `const char *source_hash_name(source_hash_alg alg)` Return `sha1` or `sha256` for the selected algorithm.
- `int source_sha256_hex(const void *data, size_t len, char *out)` Hash the bytes and write 64 lowercase digits and a NUL on success.
- `int source_hash_buffer(source_hash_alg alg, const void *data, size_t len, source_oid *out)` Hash raw bytes without a Git header or collision checks.
- `int source_hash_git_object(source_hash_alg alg, const char *type, const void *data, size_t len, bool detect_collision, source_oid *out)` Hash a Git object with its type, decimal length, NUL and payload. A null type omits the header.
- `int source_hash_file_as_blob(source_hash_alg alg, int fd, uint64_t size, bool detect_collision, source_oid *out)` Hash the open descriptor as a blob from its current position to EOF. Reject a byte count different from `size`. The caller closes the descriptor.

## Compressed input in inflate.h

Define `SOURCE_USE_SYS_ZLIB` to use the system zlib instead of the built-in decoder.

- `int source_zlib_inflate(const uint8_t *src, size_t src_len, uint8_t **out_buf, size_t *out_len, size_t expected_len, size_t *consumed_out)` Expand a zlib stream into allocated memory. `expected_len` sets initial capacity. Read `out_len` for the actual length and optionally get the input byte count. Free the result.
- `int source_zlib_inflate_into(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap)` Expand the whole stream into caller storage. Reject output that exceeds capacity.
- `int source_zlib_inflate_prefix(const uint8_t *src, size_t src_len, uint8_t *dst, size_t max_out, size_t *out_len)` Stop after the requested prefix or the stream end. Read `out_len` for bytes produced. A prefix does not validate the rest of the stream.

## Configuration in config.h

`source_config` in `source.h` holds effective settings. Initialization clears the structure, selects SHA-1 and index version 4, and enables file modes, ctime, symlinks and automatic includes.

| Members | Meaning |
| --- | --- |
| `index_version`, `index_version_explicit`, `hash_alg` | Index format, explicit selection and object hash. |
| `ignore_case`, `file_mode`, `trust_ctime`, `symlinks` | Filesystem comparisons and link handling. |
| `autocrlf`, `autocrlf_input`, `eol_crlf` | Line ending conversion and checkout format. |
| `sparse_checkout`, `sparse_checkout_cone` | Sparse path selection and cone mode. |
| `is_bare`, `auto_include`, `worktree_config`, `relative_worktrees` | Repository layout, ignored additions, local settings and administrative links. |
| `has_reftable`, `has_include_if`, `has_fsmonitor`, `has_config_hooks`, `has_content_filter`, `has_promisor` | Features that affect native command selection. |
| `hooks_path`, `attributes_file`, `excludes_file` | Path buffers for hooks, attributes and ignore rules. |

`source_config_extra` supplies branch and repository details.
Its `auto_setup_merge` uses `source_auto_setup_merge`.
The values in order are `SOURCE_ASM_TRUE` at 0, `SOURCE_ASM_FALSE` at 1, `SOURCE_ASM_ALWAYS` at 2, `SOURCE_ASM_SIMPLE` at 3 and `SOURCE_ASM_INHERIT` at 4.

| Members | Meaning |
| --- | --- |
| `log_all_ref_updates_explicit`, `log_all_ref_updates` | Whether configuration sets reflog updates and their value. |
| `has_onbranch_include`, `has_gitdir_include`, `has_worktree_rel_include` | Conditions that can change settings for a new checkout. |
| `guess_remote`, `has_custom_fetch`, `default_remote` | Remote guessing, nonstandard mappings and preferred remote. |
| `configured_remotes`, `configured_remotes_len` | Remote names separated by newlines and their byte count. |
| `shared_repository`, `has_attr_tree`, `has_worktree`, `common_bare` | Shared access, attribute source, explicit worktree and common repository layout. |
| `ignore_stat`, `has_invalid_config` | Whether Git ignores stat changes or the parser found invalid settings. |

- `void source_config_init(source_config *cfg)` Set the defaults above.
- `bool source_config_parse_bool(const char *val, bool fallback)` Parse a Git boolean without unit suffixes. Use the fallback for invalid input.
- `bool source_config_list(source_buf *list)` Replace the buffer with Git's NUL-delimited configuration and origins.
- `char *source_config_next(const source_buf *list, size_t *pos, const char **origin, char **value, source_hash_ctx *auth)` Read one key and value in place. Pass `origin` for lists with origins. When supplied, `auth` hashes the complete record after the origin, before splitting.
- `int source_config_load(const char *git_dir, const char *common_dir, const char *worktree_dir, const char *target_branch, source_config *cfg, source_config_extra *extra)` Load system, user, repository and worktree settings, then environment overrides. Supply a target branch and extra settings as needed.
- `int source_config_load_target(const char *config_git_dir, const char *match_git_dir, const char *common_dir, const char *worktree_dir, const char *target_branch, source_config *cfg, source_config_extra *extra)` Read worktree configuration under `config_git_dir` but evaluate Git directory conditions against `match_git_dir`.
