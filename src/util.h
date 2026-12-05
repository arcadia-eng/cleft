#ifndef CLEFT_UTIL_H
#define CLEFT_UTIL_H

#include "cleft.h"

void cleft_buf_init(cleft_buf *b);
void cleft_buf_free(cleft_buf *b);
void cleft_buf_reset(cleft_buf *b);
int cleft_buf_reserve(cleft_buf *b, size_t add);
int cleft_buf_append(cleft_buf *b, const void *data, size_t len);
int cleft_buf_append_str(cleft_buf *b, const char *s);
int cleft_buf_append_ch(cleft_buf *b, char c);
int cleft_buf_appendf(cleft_buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

void cleft_arena_init(cleft_arena *a, size_t block_size);
void cleft_arena_free(cleft_arena *a);
void *cleft_arena_alloc(cleft_arena *a, size_t size, size_t align);
char *cleft_arena_strndup(cleft_arena *a, const char *s, size_t len);
char *cleft_arena_strdup(cleft_arena *a, const char *s);

uint16_t cleft_get_be16(const uint8_t *p);
uint32_t cleft_get_be32(const uint8_t *p);
uint64_t cleft_get_be64(const uint8_t *p);
void cleft_put_be16(uint8_t *p, uint16_t v);
void cleft_put_be32(uint8_t *p, uint32_t v);
void cleft_put_be64(uint8_t *p, uint64_t v);

void cleft_oid_to_hex(const cleft_oid *oid, char *out);
int cleft_oid_from_hex(const char *hex, size_t hex_len, cleft_hash_alg alg, cleft_oid *out);
bool cleft_oid_eq(const cleft_oid *a, const cleft_oid *b);
bool cleft_oid_is_zero(const cleft_oid *oid);
int cleft_oid_cmp(const cleft_oid *a, const cleft_oid *b);

double cleft_now_ms(void);
void cleft_bump_nofile(void);
int cleft_cpu_count(void);

bool cleft_path_is_safe(const char *path, size_t len);
int cleft_path_join(char *out, size_t out_sz, const char *a, const char *b);
int cleft_path_dirname(const char *path, char *out, size_t out_sz);
int cleft_path_realpath(const char *path, char *out, size_t out_sz);
int cleft_path_make_abs(const char *path, char *out, size_t out_sz);
int cleft_path_relpath(const char *from_dir, const char *to_path, char *out, size_t out_sz);
bool cleft_path_is_within(const char *root_abs, const char *candidate_abs);
bool cleft_symlink_within_root(const char *root_real, const char *rel_path, const char *link_target);
bool cleft_gitignore_match_path(const char *pattern, const char *rel_path, bool anchored, bool is_dir, bool dir_only);
bool cleft_gitignore_prefix_could_match(const char *pattern, const char *dir_rel, bool anchored);

int cleft_mkdir_p(const char *path, mode_t mode);
int cleft_rm_rf(const char *path);
int cleft_write_file_locked(const char *path, const char *lock_path, const void *data, size_t len, mode_t mode);
int cleft_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode);
int cleft_read_entire_file(const char *path, uint8_t **out_data, size_t *out_len);
int cleft_write_all(int fd, const void *data, size_t len);

int cleft_run_git(const char *cwd, const char *const *argv, cleft_buf *stdout_buf, cleft_buf *stderr_buf, const void *stdin_data, size_t stdin_len);
void cleft_exec_git_worktree(int argc, char **argv);
void cleft_json_append_escaped(cleft_buf *out, const char *s);
void cleft_copy_cstr(char *dst, size_t dst_sz, const char *src);
void cleft_trim_ws_end(char *s);
bool cleft_read_trimmed_file(const char *path, char *out, size_t out_sz);
bool cleft_read_joined_trimmed_file(const char *dir, const char *name, char *out, size_t out_sz);
bool cleft_str_eq_ci(const char *a, const char *b);
bool cleft_str_eq_ci_n(const char *a, size_t alen, const char *b);
bool cleft_str_prefix_ci(const char *s, const char *pref);
bool cleft_vec_grow(void **ptr, size_t *cap, size_t need, size_t elem_sz, size_t init_cap);
char *cleft_strdup_n(const char *s, size_t len);
bool cleft_next_line(const uint8_t *raw, size_t len, size_t *pos_io, const uint8_t **line_out, size_t *line_len_out);
int cleft_parse_git_bool(const char *v, bool allow_unit_suffix);
bool cleft_resolve_tilde_path(const char *raw_path, const char *base_dir, bool require_home, char *out, size_t out_sz);

#endif
