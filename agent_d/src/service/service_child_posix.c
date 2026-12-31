// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_child_posix.c
 * @brief POSIX agent runner child transport: fork / bidirectional pipes /
 *        timed reads / group terminate-and-reap. Windows counterpart:
 *        service_child_win.c (0.1.21 P0-1).
 */

#include "io.h"

#include "agent_child_internal.h"

#if AIRY_PLATFORM_POSIX

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* fexecve 需要显式 environ。 */
extern char **environ;

/* Read one line ('\n'-terminated) from fd with timeout, short-polling a cancel
 * token (improvement 1). On success buf holds a '\n'-less null-terminated
 * string. Returns: 0=full line; 1=buffer full/truncated (buf null-terminated,
 * caller must mark it); -1=timeout/EOF/error; -2=cancel (token hit).
 * select polls in 200ms slices to keep cancellation granularity; byte-by-byte
 * reads avoid cross-line buffering. */
int agent_read_line_timeout_ex(int fd, char *buf, size_t buf_size, int timeout_s,
                               airy_cancel_token_t *token)
{
    if (buf_size < 2)
        return -1;
    uint64_t deadline_ms = airy_time_ms() + (uint64_t)(timeout_s > 0 ? timeout_s : 300) * 1000U;
    size_t pos = 0;
    while (pos < buf_size - 1) {

        if (token && airy_cancel_token_is_canceled(token))
            return -2;
        uint64_t now = airy_time_ms();
        if (now >= deadline_ms)
            return -1;
        uint32_t remain = (uint32_t)(deadline_ms - now);
        if (remain > 200U)
            remain = 200U;

        fd_set rfds;
        struct timeval tv;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        tv.tv_sec = remain / 1000U;
        tv.tv_usec = (remain % 1000U) * 1000U;
        int rv = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (rv < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (rv == 0)
            continue;
        ssize_t n = read(fd, buf + pos, 1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        int st = agent_line_step(buf, buf_size, &pos, n == 0);
        if (st != AGENT_LINE_MORE)
            return st;
    }
    return 1;
}

/* 0.1.21 D1：exec 前关闭 3 号以上的全部描述符。守护的 RPC 连接/监听 fd
 * 已置 FD_CLOEXEC，这里再兜底扫一遍，确保任何来源的 fd 都不会泄漏给 agent
 * 子进程——否则守护关闭本端后对端永远等不到 EOF，以 EOF 判完成的客户端
 * （gateway gateway_dispatch_svc_call）会在 agent.spawn/invoke 上挂到子进程退出。
 * 0/1/2 此时已分别 dup2 为子进程的 stdin/stdout/stderr。
 * max_fd 由父进程在 fork 前用 sysconf 取得：sysconf 不是 async-signal-safe，
 * 不能在 fork 后的子进程里调用。 */
static void agent_close_fds_from(int max_fd)
{
    for (int fd = 3; fd < max_fd; fd++)
        (void)close(fd);
}

/* 在父进程（fork 前）构造一份去掉指定环境变量的 envp，供子进程 execve 使用。
 * 返回 NULL 表示分配失败，调用方回退到 environ。 */
static char **agent_env_without(const char *name)
{
    if (!environ || !name)
        return NULL;

    size_t name_len = strlen(name);
    size_t count = 0;
    while (environ[count])
        count++;

    char **envp = (char **)AIRY_MALLOC((count + 1) * sizeof(char *));
    if (!envp)
        return NULL;

    size_t j = 0;
    for (size_t i = 0; i < count; i++) {
        const char *entry = environ[i];
        if (strncmp(entry, name, name_len) == 0 && entry[name_len] == '=')
            continue;
        envp[j++] = environ[i];
    }
    envp[j] = NULL;
    return envp;
}

/* Darwin 无 fexecve：把 fd 拼成 /dev/fd/N。手写整数转换，避免在 fork 后
 * 调用 snprintf（非 async-signal-safe）。 */
#if defined(__APPLE__)
static void agent_fd_path(char *buf, size_t size, int fd)
{
    static const char prefix[] = "/dev/fd/";
    const size_t plen = sizeof(prefix) - 1;
    char digits[16];
    int k = 0;
    unsigned int v = fd < 0 ? 0U : (unsigned int)fd;

    do {
        digits[k++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v && k < (int)sizeof(digits));

    if (plen + (size_t)k + 1 > size) {
        if (size > 0)
            buf[0] = '\0';
        return;
    }
    for (size_t i = 0; i < plen; i++)
        buf[i] = prefix[i];
    for (int i = 0; i < k; i++)
        buf[plen + (size_t)i] = digits[k - 1 - i];
    buf[plen + (size_t)k] = '\0';
}
#endif /* __APPLE__ */

/* fork the Agent runner child process and set up bidirectional stdin/stdout
 * pipes. Startup is chosen by spec.language:
 *   - "python" (default): python3 -m airymax_agents.runner --spec <spec>
 *   - "rust": <binary_path> --spec <spec>
 * Uses execvp (no shell, no injection risk).
 * Returns 0 on success with out_pid/out_stdin/out_stdout filled; -1 on failure.
 * stderr is redirected to <airy_log_dir>/agent_<agent_id>.log for debugging. */
int agent_spawn_child(const char *spec, const char *agent_id, long *out_pid, int *out_stdin,
                      int *out_stdout)
{
    char lang[16] = {0};
    agent_spec_language(spec, lang, sizeof(lang));

    /* 所有可能分配内存/格式化字符串/读环境的准备都在 fork 前完成。
     * fork 后的子进程只允许 async-signal-safe 调用（open/dup2/close/
     * fstat/execve/_exit），否则多线程守护可能在子进程里死锁。 */
    int is_rust = (strcmp(lang, "rust") == 0);

    char log_path[AIRY_PATH_MAX] = {0};
    agent_child_log_path(agent_id, log_path, sizeof(log_path));

    char bin_path[AIRY_PATH_MAX] = {0};
    int rust_ok = 0;
    if (is_rust) {
        agent_spec_rust_bin(spec, bin_path, sizeof(bin_path));
        rust_ok = bin_path[0] != '\0' && agent_bin_path_admissible(bin_path);
    }

    /* 解释器不经 PATH 搜索：守护继承的 PATH 可被调用方污染，
     * execvp("python3") 会执行任意同名程序。只在系统目录中按固定顺序查找。 */
    static const char *const py_candidates[] = {
        "/usr/bin/python3",
        "/usr/local/bin/python3",
        "/bin/python3",
    };
    const char *py_path = NULL;
    for (size_t i = 0; i < sizeof(py_candidates) / sizeof(py_candidates[0]); i++) {
        if (access(py_candidates[i], X_OK) == 0) {
            py_path = py_candidates[i];
            break;
        }
    }

    /* 0.1.14：Python 子进程需剥离 LD_LIBRARY_PATH（自包含 lib 会污染系统扩展），
     * 但 unsetenv 不是 async-signal-safe，故在父进程构造 envp。 */
    char **py_env = agent_env_without("LD_LIBRARY_PATH");

    long max_fd_long = sysconf(_SC_OPEN_MAX);
    if (max_fd_long < 0 || max_fd_long > 65536)
        max_fd_long = 65536;
    int max_fd = (int)max_fd_long;

    int stdin_pipe[2], stdout_pipe[2];
    if (pipe(stdin_pipe) < 0) {
        AIRY_FREE(py_env);
        return -1;
    }
    if (pipe(stdout_pipe) < 0) {
        close(stdin_pipe[0]);
        close(stdin_pipe[1]);
        AIRY_FREE(py_env);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(stdin_pipe[0]);
        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        close(stdout_pipe[1]);
        AIRY_FREE(py_env);
        return -1;
    }

    if (pid == 0) {
        /* 子进程只允许 async-signal-safe 调用：setpgid/close/dup2/open/
         * fstat/execve/fexecve/_exit。所有格式化、内存分配与 getenv 都已在
         * fork 前完成（多线程守护若在子进程里 malloc 可能死锁）。 */

        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        /* Improvement 1: create own process group (setpgid(0,0)) so termination
         * cascades SIGTERM/SIGKILL to all processes spawned by the runner
         * (graceful kill of the whole process tree). */
        setpgid(0, 0);
        if (dup2(stdin_pipe[0], STDIN_FILENO) < 0)
            _exit(127);
        if (dup2(stdout_pipe[1], STDOUT_FILENO) < 0)
            _exit(127);
        close(stdin_pipe[0]);
        close(stdout_pipe[1]);

        /* stderr -> log file (best-effort; on failure inherit parent stderr). */
        int log_fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log_fd >= 0) {
            dup2(log_fd, STDERR_FILENO);
            close(log_fd);
        }

        /* 0.1.21 D1：此后不再需要任何来自守护的描述符。 */
        agent_close_fds_from(max_fd);

        if (is_rust && rust_ok) {
            char *argv[] = {
                bin_path,
                (char *)"--spec",
                (char *)spec,
                NULL,
            };
            /* A2：admissible 校验与 exec 之间存在 TOCTOU（路径可被替换/
             * 换链）。改为 open 后 fstat 复核，再用 fexecve 执行同一个
             * inode——校验的文件与实际执行的字节流一致，路径不再是信任
             * 边界。 */
            int exec_fd = open(bin_path, O_RDONLY | O_CLOEXEC);
            if (exec_fd >= 0) {
                struct stat st;
                if (fstat(exec_fd, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0) {
#if defined(__APPLE__)
                    /* Darwin 无 fexecve；/dev/fd/N 由已打开的 fd 解析，
                     * 执行对象仍是 fstat 复核过的同一 inode。 */
                    char fd_path[64];
                    agent_fd_path(fd_path, sizeof(fd_path), exec_fd);
                    execve(fd_path, argv, environ);
#else
                    fexecve(exec_fd, argv, environ);
#endif
                }
                close(exec_fd);
            }
            /* Rust 执行失败则落到 Python fallback。 */
        }

        /* Python runner (default & fallback path)：py_env 已在父进程剥离
         * LD_LIBRARY_PATH（0.1.14 修复），避免打包 libsqlite3 污染系统扩展。 */
        if (py_path) {
            char *argv[] = {
                (char *)py_path, (char *)"-m", (char *)"airymax_agents.runner",
                (char *)"--spec", (char *)spec, NULL,
            };
            execve(py_path, argv, py_env ? py_env : environ);
        }

        _exit(127);
    }

    close(stdin_pipe[0]);
    close(stdout_pipe[1]);
    AIRY_FREE(py_env);
    *out_pid = (long)pid;
    *out_stdin = stdin_pipe[1];
    *out_stdout = stdout_pipe[0];

    /* 2026-08-25：spawn 成功后收敛 agent 子进程日志数量（保留最近 64 个）。 */
    agent_logs_prune();
    return 0;
}

/* Reap the child process and close the pipe handles (terminate / invoke
 * failure / destroy calls). First SIGTERM the process group, wait up to 2
 * seconds, SIGKILL the group if it still does not exit, then waitpid reaps the
 * group-leader zombie (the child called setpgid(0,0) at spawn, so the negative
 * pid signal cascades to all processes spawned by the runner). */
void agent_kill_and_reap(long *pid_ptr, int *stdin_ptr, int *stdout_ptr)
{
    pid_t pid = (pid_t)*pid_ptr;
    if (pid <= 0)
        return;

    kill(-pid, SIGTERM);

    for (int i = 0; i < 20; i++) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || r < 0)
            break;

        airy_sleep_ms(100);
    }

    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == 0) {
        kill(-pid, SIGKILL);
        waitpid(pid, &status, 0);
    }

    if (*stdin_ptr >= 0) {
        close(*stdin_ptr);
        *stdin_ptr = -1;
    }
    if (*stdout_ptr >= 0) {
        close(*stdout_ptr);
        *stdout_ptr = -1;
    }
    *pid_ptr = -1;
}

#else /* !AIRY_PLATFORM_POSIX */

/* Avoid an empty translation unit under -Wpedantic on Windows. */
typedef int agent_child_posix_unused_t;

#endif /* AIRY_PLATFORM_POSIX */
