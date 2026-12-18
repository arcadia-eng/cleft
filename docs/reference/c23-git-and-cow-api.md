# C23 Git and copy-on-write API

Open the object database with the repository's hash algorithm. Keep donor indexes alive until the checkout finishes.
The [core API](c23-core-api.md#error-values) defines the integer result codes.
The comparison and search functions below describe their own return values.

## Object database in odb.h

`source_obj_type` uses Git pack type numbers.
`SOURCE_OBJ_NONE` is 0. `SOURCE_OBJ_COMMIT`, `SOURCE_OBJ_TREE`, `SOURCE_OBJ_BLOB` and `SOURCE_OBJ_TAG` are 1 through 4.
`SOURCE_OBJ_OFS_DELTA` at 6 locates a base by offset. `SOURCE_OBJ_REF_DELTA` at 7 names the base by object ID.

| Structure | Members and lifetime |
| --- | --- |
| `source_pack` | `idx_map` and `idx_len` describe the mapped index at `idx_path`. `pack_map` and `pack_len` describe the pack. `obj_count` and `idx_version` describe its index. |
| `source_midx` | `map` and `len` hold a multi-pack index. `pack_count` and `pack_map_idx` connect pack numbers to open packs. |
| `source_midx` chunks | `oidf` points to the fanout table, `oidl` to sorted IDs and `ooff` to offsets. `loff` and `loff_len` cover large offsets. |
| `source_delta_cache_entry` | `pack_idx` and `offset` identify cached data. `type`, `data` and `len` describe the object. `stamp` records use. |

`source_odb` owns the following state:

- `objects_dir` names the primary directory. `hash_alg` selects the ID width. `has_promisor_pack` reports packs that can refer to missing objects.
- `alt_dirs`, `alt_count` and `alt_cap` track alternate directories. `packs`, `pack_count` and `pack_cap` track open packs. `midx` holds the optional multi-pack index.
- `packs_lock` protects pack access. `pack_gen` identifies a rescan so readers can retry a miss without repeating the same scan.
- `cache_mu` protects `cache`, `cache_bytes` and `cache_clock`. `SOURCE_DELTA_CACHE_SLOTS` sets 256 slots. `SOURCE_DELTA_CACHE_MAX_BYTES` limits the cache to 16 MiB.

- `int source_odb_open(source_odb *odb, const char *common_dir, source_hash_alg alg)` Initialize the database under the common Git directory. Discover alternates and packs.
- `void source_odb_close(source_odb *odb)` Release mappings, cache entries and locks after all readers finish.
- `int source_odb_read(source_odb *odb, const source_oid *oid, source_obj_type *type_out, uint8_t **data_out, size_t *len_out)` Read the reconstructed type and payload. The caller frees `data_out` storage. Use `len_out` for binary data.
- `int source_odb_read_header(source_odb *odb, const source_oid *oid, source_obj_type *type_out)` Read the object type without returning a payload. Follow delta bases to identify the type.
- `int source_odb_blob_size(source_odb *odb, const source_oid *oid, uint64_t *size_out)` Return a blob's logical byte count without allocating its full contents.
Lookups search packs and loose objects, including alternates. A miss can trigger a pack rescan before `SOURCE_ERR_NOTFOUND`.
A header lookup does not verify every payload byte.

## References in refs.h

Pass the checkout's private `git_dir` for `HEAD` and other worktree refs.
Pass `common_dir` for shared refs and `packed-refs`. Use full names such as `refs/heads/topic` where a parameter says `full_ref`.

- `int source_refs_read_head(const char *git_dir, const char *common_dir, source_hash_alg alg, source_oid *oid_out, char *symref_out, size_t symref_sz)` Resolve `HEAD` into an ID. The optional target buffer receives the first symbolic ref or an empty string for detached HEAD.
- `int source_refs_resolve_ref(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *refname, source_oid *oid_out)` Follow a named ref through symbolic links between refs. Look in packed refs for missing shared names.
- `int source_refs_resolve_commitish(const char *git_dir, const char *common_dir, const char *worktree_dir, source_odb *odb, const char *spec, source_oid *commit_oid_out, source_oid *tree_oid_out, char *resolved_branch_out, size_t resolved_branch_sz)` Resolve a revision to a commit and root tree. Return a branch ref when available. Handle first-parent steps such as `HEAD~2` and ask Git about other expressions.
- `int source_refs_commit_tree(source_odb *odb, const source_oid *commit_oid, source_oid *tree_oid_out, source_oid *first_parent_out, bool *has_parent_out)` Peel tags and read the commit's root tree. Optionally return the first parent and whether one exists.
- `bool source_refs_is_valid_branch_name(const char *branch)` Check branch syntax. Reject empty components, `HEAD`, a leading hyphen and components ending in `.lock`.
- `bool source_refs_has_df_conflict(const char *common_dir, const char *full_ref)` Detect file and directory conflicts in loose and packed names. For example, `topic` blocks `topic/fix`.
- `bool source_refs_branch_exists(const char *common_dir, const char *branch)` Check for a loose or packed local branch by short name or full heads ref.
- `bool source_refs_is_symref(const char *common_dir, const char *full_ref)` Check whether the loose ref contains a symbolic target.
- `int source_refs_is_ambiguous_name(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *name)` Return 0 for no ambiguity, 1 for ambiguity or an allocation failure, and -1 for an I/O failure.
- `int source_refs_check_worktrees(const char *common_dir, const char *full_ref, bool check_main_head, const char *dest, bool *locked, char *holder)` Check branch use and destination conflicts. Return `SOURCE_ERR_EXISTS` on conflict. Request the destination lock state with `locked` or the branch holder with a `SOURCE_PATH_MAX` buffer.
- `int source_refs_write_branch(const char *common_dir, const char *full_ref, const source_oid *oid, bool allow_overwrite)` Write a loose ID through an exclusive lock and rename. Unless overwrite is allowed, check for an existing branch again before publication.
Pass null for `dest` to check only branch use, or null for `full_ref` to check only the destination.
`check_main_head` adds the main checkout to the branch check. The caller must check branch use separately before writing a branch.

## Index in index.h

`source_index_entry` describes one path at one index stage.

| Members | Meaning |
| --- | --- |
| `ctime_sec`, `ctime_nsec`, `mtime_sec`, `mtime_nsec` | Change and modification times, each in seconds and nanoseconds. |
| `dev`, `ino`, `uid`, `gid`, `file_size` | Git's 32-bit device, inode, owner, group and file size fields. |
| `mode`, `oid` | Git file type and permissions, and the object ID. |
| `path`, `path_len` | Borrowed path and its byte count. |
| `flags` | `SOURCE_CE_NAMEMASK` selects length bits and `SOURCE_CE_STAGEMASK` selects stage bits. `SOURCE_CE_EXTENDED` signals extra flags. `SOURCE_CE_VALID` marks assume-unchanged. |
| `ext_flags` | `SOURCE_CE_EXT_SKIP_WORKTREE` and `SOURCE_CE_EXT_INTENT_TO_ADD` mark paths that need special handling. |

`source_index` records `version` and `index_mtime`. It owns `entries` and their `count`, an `arena` and the mapping at `mmap_base` with length `mmap_len`.
`has_root_tree` indicates a usable `root_tree_oid` from the cache tree.
Check `has_split_or_sparse` for required extensions and `has_unmerged` for nonzero stages before using entries as a normal checkout.

- `int source_index_read(const char *path, source_hash_alg alg, source_index *idx)` Map and parse a version 2, 3 or 4 index. The reader does not compare the trailing checksum. Switch checks it separately.
- `void source_index_free(source_index *idx)` Free the entries and arena and unmap the index. This invalidates borrowed paths.
- `bool source_oid_is_empty_blob(const source_oid *oid)` Recognize the empty blob ID for SHA-1 or SHA-256.
- `bool source_index_entry_is_certifiable(const source_index_entry *e, const struct timespec *index_mtime)` Test whether an ordinary file or symlink has usable stat data, safe flags and both timestamps strictly before the index time.
- `bool source_index_entry_matches_stat_ex(const source_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode, bool check_size)` Compare type, file identity, ownership, size and modification time. Optionally check change time and the executable bit. A false `check_size` uses Git's encoded size instead of requiring a size below 4 GiB.
- `bool source_index_entry_matches_stat(const source_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode)` Run the strict size comparison with the supplied time and mode policies.
- `void source_index_entry_set_stat(source_index_entry *e, const struct stat *st)` Copy stat fields into an entry. Preserve its Git mode, ID, path and flags.
- `int source_index_write(const char *path, int version, source_hash_alg alg, const source_index_entry *entries, size_t count, bool emit_cache_tree)` Serialize sorted entries with a checksum through a `.lock` file. Optionally add a cache tree. Extended flags raise version 2 to version 3.

## Checkout plans in tree.h

A `source_donor_wt` identifies a checkout by `root_dir`, `index_path` and device `dev`.
`loaded` tells the planner whether it can read `index`.
A `source_plan` owns `entries`, `count`, `cap` and an `arena`.
`has_gitattributes`, `has_case_collisions` and `attr_checkout_count` summarize paths that need extra handling.

Each `source_target_entry` records `path`, `path_len`, `dir_len`, `mode` and `oid`.
Its `action` selects a `source_entry_action`:

| Value | Action | Result |
| ---: | --- | --- |
| 0 | `SOURCE_ACT_CLONE_PATH` | Try the same path in the source checkout. |
| 1 | `SOURCE_ACT_CLONE_OID` | Try a donor with matching content by ID. |
| 2 | `SOURCE_ACT_MATERIALIZE` | Write the blob when no clone supplies the file. |
| 3 | `SOURCE_ACT_SYMLINK` | Create a link with the blob as its target. |
| 4 | `SOURCE_ACT_GITLINK` | Handle a submodule entry. |
| 5 | `SOURCE_ACT_ATTR_CHECKOUT` | Ask Git to apply checkout attributes. |
| 6 | `SOURCE_ACT_SKIP_SPARSE` | Keep the index entry without writing the path. |

`donor_wt_idx` selects the checkout. `donor_entry` borrows its index entry.
`verify_donor` requests content checks. `case_collision` flags a name conflict.
`materialized` tracks completion and `has_stat` tells the index writer when it can read `out_stat`.

- `int source_plan_build(const source_config *cfg, source_odb *odb, const char *common_dir, const char *src_git_dir, const char *src_wt_dir, const source_oid *head_tree_oid, const source_oid *target_commit_oid, const source_oid *target_tree_oid, const source_donor_wt *donors, size_t donor_count, source_plan *plan)` Build the target path list and select actions. Try the source path before looking up donors by ID. Account for sparse checkout, case conflicts and attributes.
- `void source_plan_free(source_plan *plan)` Release plan storage without freeing donor indexes.
- `int source_plan_sort_cmp_paths(const char *a, size_t alen, const char *b, size_t blen)` Compare path bytes and use length to break a prefix tie. Return a negative, zero or positive result.
- `bool source_sparse_match_rules(const char *rules_text, size_t rules_len, bool cone, bool ignore_case, const char *path)` Test whether sparse rules select a path. Request cone matching and case folding with the two flags.
- `unsigned source_attr_blob_rules(const uint8_t *data, size_t len, bool crlf_checkout)` Scan an attributes blob for checkout or text conversion rules. `crlf_checkout` controls how the scanner treats line endings.
The attribute mask uses `SOURCE_ATTR_RULE_CHECKOUT` at bit value 1 and `SOURCE_ATTR_RULE_TEXT_CLEAN` at 2.
The scanner can stop when it finds a rule that requires checkout handling.

### Tree changes

Zero-initialize `source_diff` before a comparison. It owns the `items` array, `count`, `cap` and a `paths` arena.
Each `source_change` stores `kind`, index-shaped `before` and `after` values and an optional borrowed `donor`.
Both sides carry the path. Only an existing side supplies a mode and ID.

`source_change_kind` assigns `SOURCE_ADD`, `SOURCE_DELETE`, `SOURCE_MODIFY`, `SOURCE_MODE_CHANGE` and `SOURCE_TYPE_CHANGE` values 0 through 4 in that order.
A change of file type takes priority over an ID change. Equal IDs with changed modes give a mode change.

- `size_t source_index_lower_bound(const source_index *idx, const char *prefix, size_t plen)` Return the first entry position not less than the supplied path prefix, or the entry count.
- `int source_tree_diff(source_odb *odb, const source_oid *from, const source_oid *to, const source_index *idx, source_diff *diff)` Compare two root trees, skip equal subtrees and find matching regular-file donors in the supplied index.
- `void source_diff_free(source_diff *diff)` Release the change array and path arena. Call this after a partial comparison too.

## File cloning in cow.h

`MAX_DONORS` limits checkout selection to 16 worktrees.
`source_cow_probe_result` reports `supported`, `fs_type`, `case_sensitive`, `extent_shared_verified`, `rlimit_nofile` and a `detail` string.
A successful probe call can report an unsupported filesystem. Check `supported` before selecting the clone path.

- `static inline void open_donor_roots(const source_donor_wt *donors, size_t count, int *fds)` Open loaded donor directories into a caller array with one slot per donor. Unavailable slots contain -1.
- `static inline void close_donor_roots(const int *fds, size_t count)` Close each nonnegative descriptor in the array.
- `static inline size_t dedup_source(const source_plan *plan, size_t idx, size_t *tab, size_t mask)` Find a prior plan entry with the same ID. Otherwise record this index plus one and return `SIZE_MAX`. Supply a zeroed power-of-two table with an empty slot and a mask of capacity minus one.
- `static inline int write_odb_entry_at(source_odb *odb, int dir_fd, const char *path, source_target_entry *te, bool is_symlink)` Read a blob and create a file or symlink relative to the directory descriptor. Record stat data when available. Remove a new regular file if writing fails.
- `int source_cow_probe(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out)` Probe cloning between the two directories and collect diagnostics.
- `int source_cow_probe_add(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out)` On Linux, try `FICLONE` without the full diagnostic and extent checks.
- `bool source_cow_probe_fast(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out)` On macOS, return true when both directories share a device and the volume advertises cloning. Otherwise run the full probe.
- `int source_cow_clone_file_simple(const char *src_path, const char *dst_path, mode_t mode)` Clone one file. Linux uses the requested creation mode and can copy bytes if cloning fails. macOS uses the source clone metadata instead of `mode`.
- `int source_cow_clone_tree_simple(const char *src_path, const char *dst_path)` Clone a directory tree. macOS calls the filesystem clone operation. Linux walks directories, recreates links and clones regular files.
- `bool source_darwin_xattrs_op(int fd, const char *path, ssize_t init_sz, bool strip, bool ignore_provenance)` On macOS, inspect or strip extended attributes by descriptor or path. In inspection mode true means attributes or uncertainty. In strip mode true means success. Optionally skip `com.apple.provenance`.
- `int source_cow_materialize(const source_config *cfg, const source_add_opts *opts, source_odb *odb, const source_donor_wt *donors, size_t donor_count, const char *dest_root, source_plan *plan, source_stats *stats, volatile sig_atomic_t *cancel_flag)` Populate the destination according to the plan. Update entries and counters for the index writer. Supply a signal flag for cancellation.
The caller owns worktree registration and cleanup. See [command entry points](c23-commands-and-sync-api.md) for the code that runs the checkout.
