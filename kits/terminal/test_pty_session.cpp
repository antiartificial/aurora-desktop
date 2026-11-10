#include "pty_session.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

using aurora::terminal::PtySession;
using namespace std::chrono_literals;

namespace {

void check(bool ok, const char* message) {
    if (ok) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

int child_main() {
    termios tty{};
    if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &tty) != 0) return 10;
    if (tcgetpgrp(STDIN_FILENO) != getpgrp()) return 16;
    tty.c_lflag &= ~ECHO;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &tty) != 0) return 11;

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGWINCH);
    if (sigprocmask(SIG_BLOCK, &signals, nullptr) != 0) return 12;

    winsize size{};
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &size) != 0 ||
        size.ws_row != 24 || size.ws_col != 80) return 13;
    std::puts("ready");
    std::fflush(stdout);

    char input[32];
    if (!std::fgets(input, sizeof(input), stdin) || std::strcmp(input, "hello\n") != 0) return 14;

    int signal;
    if (sigwait(&signals, &signal) != 0 || signal != SIGWINCH ||
        ioctl(STDIN_FILENO, TIOCGWINSZ, &size) != 0 ||
        size.ws_row != 40 || size.ws_col != 100) return 15;
    std::puts("resized");
    return 7;
}

std::string read_until(int fd, std::string_view expected) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    std::string output;
    while (std::chrono::steady_clock::now() < deadline) {
        pollfd readable{fd, POLLIN, 0};
        const int result = poll(&readable, 1, 50);
        if (result < 0 && errno == EINTR) continue;
        check(result >= 0, "poll failed");
        if (result == 0) continue;
        char data[128];
        const ssize_t size = read(fd, data, sizeof(data));
        if (size < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (size <= 0) break;
        output.append(data, static_cast<size_t>(size));
        if (output.find(expected) != std::string::npos) return output;
    }
    std::fprintf(stderr, "expected %.*s, got %s\n", static_cast<int>(expected.size()),
                 expected.data(), output.c_str());
    std::exit(1);
}

int wait_status(PtySession& session) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (const auto status = session.PollExit()) return *status;
        std::this_thread::sleep_for(5ms);
    }
    check(false, "PTY child did not exit");
    std::abort();
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--child") == 0) return child_main();
    if (argc == 2 && std::strcmp(argv[1], "--linger") == 0) {
        std::puts("lingering");
        std::fflush(stdout);
        for (;;) pause();
    }

    PtySession session({"/proc/self/exe", "--child"}, 24, 80);
    const int flags = fcntl(session.fd(), F_GETFL);
    const int fd_flags = fcntl(session.fd(), F_GETFD);
    check(flags >= 0 && (flags & O_NONBLOCK) != 0, "PTY master must be nonblocking");
    check(fd_flags >= 0 && (fd_flags & FD_CLOEXEC) != 0, "PTY master must close on exec");

    read_until(session.fd(), "ready");
    check(!session.PollExit(), "child exited before receiving input");
    check(write(session.fd(), "hello\n", 6) == 6, "could not write PTY input");
    session.Resize(40, 100);
    read_until(session.fd(), "resized");
    const int status = wait_status(session);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 7, "wrong child exit status");
    check(session.PollExit() == status, "exit status was not retained");

    PtySession missing({"/proc/self/nonexistent-aurora-shell"}, 24, 80);
    read_until(missing.fd(), "could not execute child");
    const int missing_status = wait_status(missing);
    check(WIFEXITED(missing_status) && WEXITSTATUS(missing_status) == 127, "missing command status");

    {
        PtySession lingering({"/proc/self/exe", "--linger"}, 24, 80);
        read_until(lingering.fd(), "lingering");
    }
    int child_status;
    check(waitpid(-1, &child_status, WNOHANG) == -1 && errno == ECHILD,
          "closing a session must reap its child");
}
