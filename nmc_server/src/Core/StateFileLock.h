// StateFileLock.h
// Keeps two servers from using the same saved state.
//
// Each server loads its state at the start, keeps it in memory and writes all
// of it back after a change. Two servers on one state file would therefore
// undo each other's changes, and a second start would cancel the provider
// jobs of the first and go on with its host maintenance.
#pragma once

#include <filesystem>
#include <map>
#include <mutex>
#include <string>

namespace NMC::Server {

    /// The state files this process has locked.
    ///
    /// Each state file has a lock file beside it, "<state file>.lock". Only
    /// the kernel's lock on it counts, never that it exists: the lock ends with
    /// the process however it ends, so a lock file that was left over stops
    /// nobody. The file holds the pid of the last owner, for the message only.
    /// Child processes do not inherit the lock.
    class StateFileLocks {
    public:
        enum class Outcome {
            Held,         ///< This process has the lock.
            InUse,        ///< Another process has it.
            NotWritable,  ///< The folder is missing or this user must not write in it: no lock, but this process cannot change the state either.
            Failed        ///< Nobody can tell whether another server uses the file.
        };
        struct Result {
            Outcome outcome;
            std::string why;  ///< Empty for Held.
            bool held() const { return outcome == Outcome::Held; }
        };
        using LockCall = int (*)(int fd, int operation);

        /// @p lockCall is flock(); tests put another one in its place.
        explicit StateFileLocks(LockCall lockCall = nullptr);
        ~StateFileLocks();
        StateFileLocks(const StateFileLocks&) = delete;
        StateFileLocks& operator=(const StateFileLocks&) = delete;

        /// The locks of the running server. They last as long as the process.
        static StateFileLocks& ofThisProcess();

        /// Locks @p stateFile until the end of the process, without waiting.
        /// Held again when this process already has it.
        Result take(const std::filesystem::path& stateFile);

    private:
        LockCall lockCall_;
        std::mutex mutex_;
        std::map<std::string, int> held_;  ///< state file -> descriptor of its lock file
    };

} // namespace NMC::Server
