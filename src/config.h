#ifndef CLEFT_CONFIG_H
#define CLEFT_CONFIG_H

#include "cleft.h"

void cleft_config_init(cleft_config *cfg);
int cleft_config_load(const char *git_dir, const char *common_dir, const char *worktree_dir, cleft_config *cfg);

#endif
