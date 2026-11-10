#pragma once

#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace aurora::terminal {

// Owns one Linux pseudo-terminal and its child. Start with an executable path
// and its arguments (including argv[0]); PATH lookup belongs to the caller.
class PtySession {
public:
    PtySession(const std::vector<std::string>& argv, unsigned short rows, unsigned short columns);
    ~PtySession();

    PtySession(const PtySession&) = delete;
    PtySession& operator=(const PtySession&) = delete;

    // Borrowed, nonblocking master fd for poll/read/write. Linux reports EIO
    // once the slave closes and its final output has been read.
    int fd() const { return fd_; }
    void Resize(unsigned short rows, unsigned short columns);

    // A waitpid status, or nullopt while the child is running. Draining PTY
    // output is separate from observing the child exit.
    std::optional<int> PollExit();

private:
    int fd_ = -1;
    pid_t child_ = -1;
    std::optional<int> status_;
};

} // namespace aurora::terminal
