/* shellloom — 会话目录、上下文块、会话匹配与导出。 */
#ifndef SHELLLOOM_SESSION_H
#define SHELLLOOM_SESSION_H

#include "json.h"

typedef struct {
    char *path;
    char *id;
    char *cwd;
    char *project;         /* 项目目录（链接 worktree 会话为原目录，否则同 cwd） */
    char *worktree_branch; /* 非空表示会话运行在链接 git worktree 中 */
    char *worktree_base;
    char *created;
    char *title;
    char *parent_id;       /* 由 /fork 创建时记录的来源会话 ID */
    int interactive;
} SessionInfo;

char *sessions_dir(void);
char *session_new_id(void);
/* 新建会话目录：写入 prompt.md、config.json、session.json。返回目录路径。 */
char *session_create(const char *cwd, int interactive, const Json *config);
int session_read_info(const char *dir, SessionInfo *out);
void session_info_free(SessionInfo *info);
int session_set_title(const char *dir, const char *title);

/* 按目录名倒序返回全部会话目录（调用者 free 数组和每项）。 */
char **session_list_all(int *count);
/* 当前目录最近一次会话；interactive_only 为真时只看交互会话。 */
char *session_for_cwd(const char *cwd, int interactive_only);
/* 按 ID 前缀匹配；*>1 表示歧义，0 成功。 */
char *session_resolve(const char *prefix, int *matches);
char *session_latest(void);
char *session_fork(const char *dir);
int session_trash(const char *dir);
/* 把会话关联到链接 worktree：更新 session.json 的 cwd/project/worktree（config.json 由调用者更新）。 */
int session_set_worktree(const char *dir, const char *project, const char *workdir,
                         const char *branch, const char *base);

/* 上下文块（环境、AGENTS.md、技能列表）。 */
char *session_context_block(const char *cwd, int include_project);
/* 列出当前目录可见技能（name / description / path），用于 `shellloom skills`。 */
char *session_skills_text(const char *cwd, int include_project);
/* 技能列表（所有目录，后面的覆盖前面的同名项）。 */
typedef struct {
    char *name;
    char *description;
    char *path;
    int model_invocation;
} SessionSkill;
SessionSkill *session_skills(const char *cwd, int include_project, int *count);
void session_skills_free(SessionSkill *skills, int count);
/* 展开用户斜杠命令（~/.shellloom/commands 与项目 .shellloom/commands 下的 .md 文件、技能名、
 * 内置 /init、/review）以及消息中提到的技能；无匹配返回 NULL。 */
char *session_expand_command(const char *cwd, const char *text, int include_project);
/* 仅供消息内联技能展开；无变化返回 NULL。 */
char *session_expand_inline_skills(const char *cwd, const char *text, int include_project);
/* 可选用户命令名（不含开头 /，已排序去重），用于交互式补全。 */
char **session_user_command_names(const char *cwd, int include_project, int *count);
void session_user_command_names_free(char **names, int count);
/* 项目说明文件（AGENTS.md / CLAUDE.md），返回路径数组，数量写入 count。 */
char **session_project_files(const char *cwd, int *count);

/* 导出：Markdown 或带样式的 HTML。 */
char *session_export_markdown(const char *dir, int max_output_lines);
char *session_export_html(const char *dir);
/* 去掉交互/无界面首条消息前的 <context>...</context> 块，只留下用户文本。 */
const char *session_strip_context_prefix(const char *text);

#endif
