#include "pty_session.h"

#include <cerrno>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdexcept>
#include <system_error>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstring>

extern char** environ;

namespace aurora::terminal {
namespace {

void stop_child(pid_t child) {
    int status;
    pid_t result;
    do {
        result = waitpid(child, &status, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result != 0) return;
    // forkpty makes the child a session and process-group leader. Stop the whole PTY
    // foreground group so closing the terminal also closes a shell's running editor,
    // pager, or other foreground command instead of leaving it orphaned on a dead PTY.
    if (kill(-child, SIGKILL) != 0) (void)kill(child, SIGKILL);
    do {
        result = waitpid(child, &status, 0);
    } while (result < 0 && errno == EINTR);
}

winsize window_size(unsigned short rows, unsigned short columns) {
    if (rows == 0 || columns == 0) {
        throw std::invalid_argument("PTY rows and columns must be positive");
    }
    return winsize{rows, columns, 0, 0};
}

} // namespace

PtySession::PtySession(const std::vector<std::string>& argv, unsigned short rows,
                       unsigned short columns) {
    if (argv.empty() || argv.front().empty()) {
        throw std::invalid_argument("PTY requires an executable path");
    }
    winsize size = window_size(rows, columns);
    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (const std::string& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);

    // The domain runner sets TERM=dumb so command output never assumes a
    // particular display. The PTY is an actual xterm-compatible emulator, so
    // pass the child a terminal description matching its parser and renderer.
    // Build this before fork: only async-signal-safe calls are used in the child
    // before execve.
    std::vector<std::string> environment;
    for (char** item = environ; item && *item; ++item) {
        if (std::strncmp(*item, "TERM=", 5) == 0 ||
            std::strncmp(*item, "COLORTERM=", 10) == 0) continue;
        environment.emplace_back(*item);
    }
    environment.emplace_back("TERM=xterm-256color");
    environment.emplace_back("COLORTERM=truecolor");
    std::vector<char*> envp;
    envp.reserve(environment.size() + 1);
    for (std::string& item : environment) envp.push_back(item.data());
    envp.push_back(nullptr);

    child_ = forkpty(&fd_, nullptr, nullptr, &size);
    if (child_ < 0) throw std::system_error(errno, std::generic_category(), "forkpty");
    if (child_ == 0) {
        execve(args[0], args.data(), envp.data());
        const int error = errno;
        constexpr char message[] = "aurora-terminal: could not execute child\n";
        const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
        (void)written;
        _exit(error == ENOENT ? 127 : 126);
    }

    const int flags = fcntl(fd_, F_GETFL);
    if (flags < 0 || fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0 ||
        fcntl(fd_, F_SETFD, FD_CLOEXEC) < 0) {
        const int error = errno;
        close(fd_);
        stop_child(child_);
        throw std::system_error(error, std::generic_category(), "configure PTY master");
    }
}

PtySession::~PtySession() {
    close(fd_);
    if (!status_) stop_child(child_);
}

void PtySession::Resize(unsigned short rows, unsigned short columns) {
    const winsize size = window_size(rows, columns);
    if (ioctl(fd_, TIOCSWINSZ, &size) < 0) {
        throw std::system_error(errno, std::generic_category(), "resize PTY");
    }
}

std::optional<int> PtySession::PollExit() {
    if (status_) return status_;
    int status;
    pid_t result;
    do {
        result = waitpid(child_, &status, WNOHANG);
    } while (result < 0 && errno == EINTR);
    if (result < 0) throw std::system_error(errno, std::generic_category(), "wait for PTY child");
    if (result == child_) status_ = status;
    return status_;
}

} // namespace aurora::terminal
