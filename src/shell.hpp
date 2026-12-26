#pragma once
#include "base.hpp"
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace mpa {
// Linux service only. Keep the caller's systemd sandbox and discard inherited handles and environment.
inline J runShell(const string& command) {
    require(getuid() != 0 && geteuid() == getuid() && getgid() != 0 && getegid() == getgid(),
            "Shell requires an unprivileged user");
    require(!command.empty() && command.find('\0') == string::npos, "Invalid command");
    int fd[2];
    require(pipe2(fd, O_CLOEXEC) == 0, "Shell pipe failed");
    const char* cmd = command.c_str();
    const char* env[] = {"PATH=/usr/local/bin:/usr/bin:/bin", "LANG=C.UTF-8", "HOME=/var/lib/mpa", nullptr};
    pid_t pid = fork();
    if (pid == 0) {
        int in = open("/dev/null", O_RDONLY);
        if (setpgid(0, 0) || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || in < 0 ||
            dup2(in, 0) < 0 || dup2(fd[1], 1) < 0 || dup2(fd[1], 2) < 0 || close_range(3, ~0U, 0))
            _exit(126);
        execle("/bin/sh", "sh", "-c", cmd, static_cast<char*>(nullptr), env);
        _exit(127);
    }
    close(fd[1]);
    if (pid < 0) {
        close(fd[0]);
        throw Error("Shell fork failed");
    }
    setpgid(pid, pid);
    pollfd stream{fd[0], POLLIN, 0};
    string output;
    bool truncated = false, exited = false, failed = false;
    int status = 0;
    while (!stopping) {
        if (!exited) {
            auto rc = waitpid(pid, &status, WNOHANG);
            if (rc < 0 && errno == EINTR) continue;
            if (rc < 0) { failed = true; break; }
            exited = rc == pid;
        }
        int ready = poll(&stream, 1, exited ? 0 : 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { failed = true; break; }
        if (!ready && exited) break;
        if (!ready) continue;
        char buf[4096];
        auto n = read(fd[0], buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { failed = true; break; }
        if (!n) { stream.fd = -1; continue; }
        // Drain the entire pipe, but send only a preview into the model context.
        size_t take = std::min<size_t>(n, 16000 - output.size());
        output.append(buf, take);
        truncated |= take < size_t(n);
        if (exited && truncated) break;
    }
    close(fd[0]);
    if (!exited) {
        kill(-pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
    require(exited && !failed, "Shell interrupted");
    return {{"exit_code", WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status)},
            {"output", output}, {"truncated", truncated}};
}
} // namespace mpa
