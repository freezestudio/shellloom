/* shellloom — 逐轮文件快照与 /undo（基于会话私有 git 仓库，不触碰项目自身 .git）。 */
#ifndef SHELLLOOM_SNAPSHOT_H
#define SHELLLOOM_SNAPSHOT_H

/* 记录工作目录当前状态为一个检查点；items 为该时刻的 transcript 条目数（供 /rewind 使用）。
 * 失败时返回 NULL（例如 git 不可用）。 */
char *snapshot_checkpoint(const char *session_dir, const char *workdir, const char *label, long items);
/* 回合结束时记录工作目录的“之后”状态，供 /undo 检测回合结束后的外部修改冲突。 */
void snapshot_finish_turn(const char *session_dir, const char *workdir);
/* 撤销最近一次检查点以来的文件改动并弹出该检查点。
 * 返回 0 已恢复、1 无可撤销/无文件变化、2 检测到回合结束后的外部修改冲突（未恢复）、-1 错误；
 * force 为真时忽略外部修改冲突直接覆盖。summary 为 malloc 文案。
 * items_out/label_out/had_entry 可为 NULL；成功/无变化时返回该检查点的 items 与 label。 */
int snapshot_undo(const char *session_dir, const char *workdir, int force, long *items_out, char **label_out,
                  char **summary_out, int *had_entry);

#endif
