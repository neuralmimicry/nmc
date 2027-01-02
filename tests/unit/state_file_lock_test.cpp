// Unit tests for StateFileLocks, which keeps two servers off one state file.
// Two objects in this process stand for two servers: like two processes, they
// open the lock file separately, and only the kernel's lock decides.

#include "../../nmc_server/src/Core/StateFileLock.h"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
    using NMC::Server::StateFileLocks;
    using Outcome = StateFileLocks::Outcome;

    int failures = 0;

    void check(bool condition, const std::string& name) {
        std::cout << (condition ? "ok   " : "FAIL ") << name << "\n";
        if (!condition) {
            ++failures;
        }
    }

    std::string contentOf(const std::filesystem::path& path) {
        std::ifstream in(path);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    void write(const std::filesystem::path& path, const std::string& content) {
        std::ofstream out(path, std::ios::trunc);
        out << content;
    }

    struct Folder {
        std::filesystem::path path;
        Folder() {
            char pattern[] = "/tmp/nmc-state-file-lock-test-XXXXXX";
            const char* made = ::mkdtemp(pattern);
            if (!made) {
                std::cerr << "no temporary folder\n";
                std::exit(1);
            }
            path = made;
        }
        ~Folder() {
            ::chmod(path.c_str(), 0700);
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
        Folder(const Folder&) = delete;
        Folder& operator=(const Folder&) = delete;
    };

    int noLocks(int, int) {
        errno = ENOLCK;
        return -1;
    }

    int interrupted = 0;
    int interruptedOnce(int, int) {
        errno = EINTR;
        return interrupted++ == 0 ? -1 : 0;
    }

    void testOneOwner() {
        const Folder folder;
        const std::filesystem::path state = folder.path / "state.json";
        const std::string pid = std::to_string(::getpid());
        {
            StateFileLocks first;
            check(first.take(state).held() && first.take(state).held(), "the owner has the lock, also when asked again");
            check(contentOf(folder.path / "state.json.lock") == pid + "\n", "the lock file holds the pid and nothing else");
            check(!std::filesystem::exists(state), "the state file itself is not touched");

            StateFileLocks second;
            const auto refused = second.take(state);
            check(refused.outcome == Outcome::InUse, "a second one does not get it");
            check(refused.why == "The state file " + state.string() + " is already in use by pid " + pid + ".",
                  "and hears who has it: " + refused.why);
            check(second.take(folder.path / "other.json").held(), "another state file in the same folder is free");

            std::filesystem::create_directory_symlink(folder.path, folder.path / "link");
            check(second.take(folder.path / "link" / "state.json").outcome == Outcome::InUse,
                  "another way to the same file finds the same lock");
            write(folder.path / "state.json.lock", "not a pid");
            check(second.take(state).why.find("is already in use by another process.") != std::string::npos,
                  "anything but a pid in the lock file is not repeated");
        }
        check(std::filesystem::exists(folder.path / "state.json.lock"), "the lock file stays");
        StateFileLocks next;
        check(next.take(state).held(), "and stops nobody once its owner has ended");
    }

    void testNotInherited() {
        const Folder folder;
        StateFileLocks locks;
        locks.take(folder.path / "state.json");
        bool found = false;
        struct stat lock {};
        ::stat((folder.path / "state.json.lock").c_str(), &lock);
        for (int fd = 3; fd < 256; ++fd) {
            struct stat info {};
            if (::fstat(fd, &info) == 0 && info.st_dev == lock.st_dev && info.st_ino == lock.st_ino) {
                found = true;
                check((::fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0, "a child process does not inherit the lock");
            }
        }
        check(found, "the lock file is open");
    }

    void testFolders() {
        const Folder folder;
        StateFileLocks locks;
        check(locks.take(folder.path / "missing" / "state.json").outcome == Outcome::NotWritable,
              "a missing folder is reported as not writable");
        if (::geteuid() == 0) {
            std::cout << "skip a folder without write access: root may write everywhere\n";
        } else {
            ::chmod(folder.path.c_str(), 0500);
            check(locks.take(folder.path / "state.json").outcome == Outcome::NotWritable, "so is a folder without write access");
            ::chmod(folder.path.c_str(), 0700);
        }
        check(locks.take(folder.path / "state.json").held(), "the same file can be locked once the folder allows it");

        std::filesystem::create_directory(folder.path / "odd.json.lock");
        check(locks.take(folder.path / "odd.json").outcome == Outcome::Failed,
              "a lock file that cannot be opened in a writable folder is a failure");
    }

    void testFileSystemWithoutLocks() {
        const Folder folder;
        StateFileLocks without(&noLocks);
        const auto refused = without.take(folder.path / "state.json");
        check(refused.outcome == Outcome::Failed && refused.why.find("Its file system must support file locks.") != std::string::npos,
              "a file system without locks is a failure, not a free file: " + refused.why);
        check(without.take(folder.path / "state.json").outcome == Outcome::Failed, "and stays one");
        StateFileLocks slow(&interruptedOnce);
        check(slow.take(folder.path / "state.json").held() && interrupted == 2, "a signal during the call is no answer");
    }
}

int main() {
    testOneOwner();
    testNotInherited();
    testFolders();
    testFileSystemWithoutLocks();
    if (failures) {
        std::cout << failures << " state file lock check(s) failed\n";
        return 1;
    }
    std::cout << "all state file lock checks passed\n";
    return 0;
}
