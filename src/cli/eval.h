/* shellloom — 离线/在线评测套件：cases × variants × runs，包含评分与 JSON 报告。 */
#ifndef SHELLLOOM_EVAL_H
#define SHELLLOOM_EVAL_H

/* argv 为 eval 子命令参数；exe 为当前 shellloom 可执行文件路径（用于子进程运行 -p）。 */
int eval_run(int argc, char **argv, const char *exe);

#endif
