/* shellloom — 会话链接 git worktree：创建、合并回主目录与移除。 */
#ifndef SHELLLOOM_WORKTREE_H
#define SHELLLOOM_WORKTREE_H

/* 从 project_cwd 所在仓库创建链接工作树（新分支）。
 * branch_in 为空时自动生成 shellloom-<时间>-<随机>；成功返回工作树绝对路径，
 * branch_out/root_out/base_out 可为 NULL；失败返回 NULL 并写 err_out（malloc）。 */
char *worktree_create(const char *project_cwd, const char *branch_in, char **branch_out,
                      char **root_out, char **base_out, char **err_out);

/* 把链接工作树所在分支合并回主工作目录当前分支。
 * 拒绝主目录或工作树有未提交改动、冲突时自动 abort；返回 0 成功、-1 失败，
 * message_out 为 malloc 文案（可为 NULL）。 */
int worktree_merge(const char *worktree_dir, char **message_out);

/* 移除链接工作树（保留分支）。force 为真时允许丢弃未提交改动。
 * 返回 0 成功、-1 失败；message_out 为 malloc 文案（可为 NULL）。 */
int worktree_remove(const char *worktree_dir, int force, char **message_out);

#endif
