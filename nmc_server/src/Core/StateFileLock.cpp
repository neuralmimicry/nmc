// StateFileLock.cpp
// See StateFileLock.h for what the lock is for.

#include "StateFileLock.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace NMC::Server {

    namespace {

        // The pid in a lock file, or nothing when it holds anything else.
        std::string pidIn(int fd) {
            std::array<char, 32> text{};
            const ssize_t length = ::pread(fd, text.data(), text.size(), 0);
            std::string pid;
            for (const char character : text) {
                if (static_cast<ssize_t>(pid.size()) >= length || character < '0' || character > '9') break;
                pid.push_back(character);
            }
            return pid;
        }

        bool writePid(int fd) {
            const std::string pid = std::to_string(::getpid()) + "\n";
            return ::ftruncate(fd, 0) == 0
                   && ::pwrite(fd, pid.data(), pid.size(), 0) == static_cast<ssize_t>(pid.size());
        }

    } // namespace

    StateFileLocks::StateFileLocks(LockCall lockCall) : lockCall_(lockCall ? lockCall : &::flock) {}

    StateFileLocks::~StateFileLocks() {
        for (const auto& item : held_) {
            ::close(item.second);
        }
    }

    StateFileLocks& StateFileLocks::ofThisProcess() {
        static StateFileLocks locks;
        return locks;
    }

    StateFileLocks::Result StateFileLocks::take(const std::filesystem::path& stateFile) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (held_.count(stateFile.string()) != 0) {
            return {Outcome::Held, {}};
        }

        const std::string lockFile = stateFile.string() + ".lock";
        const std::filesystem::path folder = stateFile.has_parent_path() ? stateFile.parent_path() : ".";
        const int fd = ::open(lockFile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) {
            const std::string reason = std::strerror(errno);
            if (::faccessat(AT_FDCWD, folder.c_str(), W_OK | X_OK, AT_EACCESS) != 0) {
                return {Outcome::NotWritable, "The folder " + folder.string() + " is missing or not writable: " + reason + "."};
            }
            return {Outcome::Failed, "The lock file " + lockFile + " could not be opened: " + reason + "."};
        }

        int error = 0;
        do {
            error = lockCall_(fd, LOCK_EX | LOCK_NB) == 0 ? 0 : errno;
        } while (error == EINTR);
        if (error == EWOULDBLOCK) {
            const std::string pid = pidIn(fd);
            ::close(fd);
            return {Outcome::InUse, "The state file " + stateFile.string() + " is already in use by "
                                    + (pid.empty() ? std::string("another process") : "pid " + pid) + "."};
        }
        if (error != 0) {
            ::close(fd);
            return {Outcome::Failed, "The state file " + stateFile.string() + " could not be locked: "
                                     + std::strerror(error) + ". Its file system must support file locks."};
        }

        if (!writePid(fd)) {
            // The pid is for the message only; the lock holds all the same.
            std::cerr << "[WARN] The pid could not be written to " << lockFile << "." << std::endl;
        }
        struct stat owner {};
        if (::geteuid() == 0 && ::stat(folder.c_str(), &owner) == 0
            && ::fchown(fd, owner.st_uid, owner.st_gid) != 0) {
            // Started by root in the service's folder: the service could not
            // open this file at its next start.
            const std::string reason = std::strerror(errno);
            ::close(fd);
            return {Outcome::Failed, "The lock file " + lockFile + " could not be given to the owner of its folder: " + reason + "."};
        }
        held_[stateFile.string()] = fd;
        return {Outcome::Held, {}};
    }

} // namespace NMC::Server
