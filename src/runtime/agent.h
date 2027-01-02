/* shellloom — 智能体循环：会话状态、transcript 编辑采纳、bash 工具、计量与模型调用重试。 */
#ifndef SHELLLOOM_AGENT_H
#define SHELLLOOM_AGENT_H

#include "config.h"
#include "json.h"
#include "provider.h"
#include "util.h"

#include <pthread.h>
#include <signal.h>

typedef struct Agent Agent;

typedef struct {
    void (*session_start)(int resumed, void *ud);
    void (*log)(const char *message, void *ud);
    void (*model_call)(long turn, void *ud);
    void (*delta)(const char *kind, const char *text, void *ud);
    void (*tool_start)(const char *name, const Json *args, const char *output_path, void *ud);
    void (*tool_end)(const char *name, const Json *args, const char *result, void *ud);
    /* bash 运行期间增量输出（已写入 log/outputs 文件的新增字节）。 */
    void (*tool_output)(const char *name, const char *chunk, size_t len, void *ud);
    void (*retry)(const char *reason, double wait_s, int attempt, int max_attempts, void *ud);
    void (*usage)(long turn, const Json *meta, void *ud);
    void (*context_edit)(const Json *fields, void *ud);
    void (*compaction)(const char *kind, const Json *fields, void *ud);
    /* 交互界面接管结构化提问：返回 malloc 的结果 JSON（与 request_user_input 工具返回一致）；
     * 为 NULL 时回退到默认的 stdin 问答。仅交互会话调用。 */
    char *(*user_input)(const Json *args, void *ud);
    void *ud;
} AgentCallbacks;

struct Agent {
    char *root;
    char *log_dir;
    char *state_dir;
    char *out_dir;
    Config cfg;
    char *prompt;
    Json *items;
    char transcript_sha[65];
    long saved_len;
    long saved_bytes;
    long step_len;             /* 最近一次模型调用开始时的 saved_len；中途编辑时保留其后的条目 */
    int edited_pending;
    Json *edit_tail;
    long context_est;
    int has_context_est;
    StrBuf notes;
    Json *meta;
    int state_loaded;
    int interactive;
    int log_stderr;
    int quiet_stderr;          /* JSON 事件模式：不向 stderr 写人类可读日志 */
    int resumed;               /* 最近一次 agent_start() 是否恢复了已有状态 */
    char *shell_user;
    AgentCallbacks cb;
    int lock_fd;
    double last_retry_waited;
    int got_text_delta;
    double model_t0;           /* 当前模型请求开始时间（mono_now） */
    double first_token_s;      /* 当前模型请求首个流式增量的耗时，-1 表示未记录 */
    int in_provider_send;      /* provider_send 调用期间置 1，用于记录首 token 时间 */
    pthread_mutex_t inbox_lock;
    Json *inbox;               /* 运行中排队的用户文本（steer），在下一模型步骤前插入 */
    void *env_client;          /* 可选的远程执行环境 EnvClient（cfg.remote_env） */
};

/* 全局取消状态与信号处理 */
extern volatile sig_atomic_t sl_cancel;
void agent_reset_cancel(void);
int agent_cancelled(void);
void agent_request_cancel(void);
void agent_install_signal_handlers(void);

Agent *agent_new(const char *session_dir, int interactive);
void agent_free(Agent *a);
/* 在同一个 Agent 对象上切换到另一个会话目录（保留回调与日志设置），重新加载状态。返回 agent_start 的结果。 */
int agent_reopen(Agent *a, const char *session_dir, int interactive);
/* 加载状态/配置/提示词；返回是否恢复了已有会话。 */
int agent_start(Agent *a);
/* 恢复会话时修复未配对的工具调用。 */
int agent_repair_tool_pairs(Agent *a);

/* 无界面运行 task.md；返回进程退出码。status_out 与 summary_out 为 malloc 结果，可为 NULL。 */
int agent_run_headless(Agent *a, char **status, char **summary);
/* 在已有（或新建后未运行）的会话上以无界面方式提交一条消息。 */
int agent_run_headless_message(Agent *a, const char *task, char **status, char **summary);
/* 提交一条用户消息并运行到回合结束。status: replied / done / error / cancelled / context_full ... */
int agent_submit(Agent *a, const char *text, int interactive, char **status, char **summary);
/* 提交一条用户消息并可附带本地图片路径（交互式文件识别/粘贴路径使用）。 */
int agent_submit_with_images(Agent *a, const char *text, char **images, int nimages, int interactive,
                             char **status, char **summary);
/* 线程安全地把一条用户消息排进当前回合（steer），在下一个模型步骤前作为用户消息插入上下文。 */
void agent_queue_user_text(Agent *a, const char *text);
/* 当前排队中的消息数（线程安全）。 */
int agent_queued_count(Agent *a);
/* 取回最后一条尚未被消费的排队消息（用于 Alt+Up 恢复输入框）；没有则返回 NULL。 */
char *agent_dequeue_steer(Agent *a);
/* 当前 steer 队列文本（JSON 字符串数组，调用者 j_free）与清空（返回被清空的数组）。 */
Json *agent_steer_queue_json(Agent *a);
Json *agent_clear_steer_queue(Agent *a);
/* 手动执行一次强制上下文压缩；返回 1 已压缩，0 未压缩或失败（err_out 可为 NULL）。 */
int agent_compact_now(Agent *a, char **err_out);
/* 当前回合被中断后的收尾（关闭未完成的工具调用）。 */
void agent_interrupted(Agent *a);
/* transcript.json 编辑采纳；when 为 "before the call" / "mid-turn" / "between turns" */
void agent_load_transcript_if_edited(Agent *a, const char *when);
void agent_save_transcript(Agent *a, int good);
void agent_save_meta(Agent *a);
void agent_save_mid_turn(Agent *a);
char *agent_status_line(Agent *a);
char *agent_failure_text(Agent *a, const ProviderError *err);
/* 凭据检查：返回可为空的可读问题说明（NULL 表示可以继续）。 */
char *agent_credentials_problem(const Config *cfg);
/* 交互命令使用：保存修改后的配置到会话目录。 */
int agent_save_config(Agent *a);
void agent_journal(Agent *a, const char *kind, Json *fields);
/* 生成一条不写入 transcript/计费统计的后续问题建议（next_question）。
 * 返回 malloc 文本（可能为空字符串表示无自然后续）；失败返回 NULL 并写 err_out。 */
char *agent_suggest_next_question(Agent *a, char **err_out);
/* 在下一次模型调用前追加一条 developer 提示（立即进入 transcript）。 */
void agent_add_note(Agent *a, const char *text);
/* 交互时回合之间由用户直接分享的上下文（如 `!command` 的输出）；成功返回 0，会话被占用返回 -1。 */
int agent_add_user_context(Agent *a, const char *text);
/* 记录当前工作目录的文件快照（`snapshots: false` 可关闭）；label 用于 /undo 提示。 */
void agent_snapshot_turn(Agent *a, const char *label);
/* 撤销最近一回合的文件改动；返回 0 已恢复、1 无可撤销、2 外部修改冲突未恢复、-1 错误；
 * force 忽略外部修改冲突直接覆盖；summary 为 malloc 文案。 */
int agent_undo_files(Agent *a, int force, char **summary);
/* 同时把文件与 transcript 回退到上一条用户消息之前；返回 0 已回退、1 无可回退、2 外部修改冲突未恢复、-1 错误。 */
int agent_rewind_files(Agent *a, int force, char **summary);
void agent_log(Agent *a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* 切换后重新加载 prompt.md */
void agent_reload_prompt(Agent *a);
/* 交互界面离开会话时触发 on_session_end hook。 */
void agent_session_end(Agent *a);

#endif
