#pragma once

// Terminals the agent and the user share. Two kinds:
//
//   - interactive: a real PTY running a shell or a program (a REPL such as
//     fm_shell or python). Takes input, and the user can take it over.
//   - command: a bash tool command that outlived its time limit and kept
//     running in the background. Read-only; it can only be stopped.
//
// Output is cleaned (no colour codes, redraws collapsed), kept in memory for
// reading and in a private log. A finished terminal is reported to its chat
// exactly once: in a tool result that shows the exit, as a notice before the
// next model request of a running turn, or as a new turn when the chat is idle.

#include "platform/pty.hpp"
#include "security/security_mode.hpp"
#include "tools/command_output.hpp"
#include "util/json.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <vector>

using json = nebula::Json;

struct TerminalSpec {
    std::string chat;
    std::string name; // preferred; made unique within the chat
    std::string command;
    std::string description; // the bash call's plain-words description, if any
    std::string working_directory;
    std::string workspace_root;
    SecurityMode security_mode = SecurityMode::Default;
    bool notify = true;
    // One command of the user's own (`!cmd`): not listed, it ends when the
    // command does, and it keeps the user's pager and terminal type.
    bool one_shot = false;
    // The user's own shell in a client's panel: it ends when the client that
    // shows it goes away, so closed windows leave no shells behind.
    bool user_shell = false;
    std::string term = "xterm-256color";
    unsigned short rows = 40, columns = 160; // wide, so the agent's view rarely wraps
};

class Terminal : public std::enable_shared_from_this<Terminal> {
public:
    using Clock = std::chrono::steady_clock;
    using Observer = std::function<void(const char* data, std::size_t size)>;

    struct Waited {
        bool exited = false;
        bool matched = false;
        bool quiet = false;
        bool timed_out = false;
        bool cancelled = false;
    };

    ~Terminal();
    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

    long serial() const {
        return serial_;
    }
    std::string name() const;
    std::string chat() const;
    const std::string& command() const {
        return command_;
    }
    bool interactive() const {
        return interactive_;
    }
    const std::string& description() const {
        return description_;
    }
    // Wall-clock start, in milliseconds since the epoch.
    long long started_at_ms() const {
        return started_at_ms_;
    }
    bool running() const;
    std::optional<int> exit_code() const;
    std::string log_path() const;
    // When it exited, if it has.
    std::optional<std::chrono::steady_clock::time_point> ended_at() const;

    // A point in the output: where it ends now, and when.
    struct Mark {
        std::size_t offset = 0;
        Clock::time_point time;
    };
    Mark mark() const;
    Mark start_mark() const;

    // Blocks until the terminal exits, `until` matches output produced since
    // `since` (default: the call), or output pauses for `quiet` after some
    // arrived; at most `timeout`. Take the mark before typing, so a reply that
    // comes before the wait starts still counts.
    Waited wait(const std::optional<std::regex>& until, std::chrono::milliseconds timeout,
                std::optional<std::chrono::milliseconds> quiet, std::atomic<bool>* stop, std::optional<Mark> since = std::nullopt);
    // The output since the agent last read it, shortened like bash output,
    // with the state. Reporting an exit here counts as its one report.
    json read_new();
    // Interactive terminals only.
    bool write_input(const std::string& bytes);
    // A program, not the terminal's shell, is reading the keyboard.
    bool program_in_foreground() const;
    void resize(unsigned short rows, unsigned short columns);
    // Ctrl-C for interactive terminals; stopping for command terminals.
    void interrupt();
    void stop();

    // Raw bytes as they arrive, for a live view. The snapshot replays recent output.
    int add_observer(Observer observer);
    void remove_observer(int id);
    std::string raw_snapshot() const;
    // The raw bytes from an absolute offset on, waiting up to `timeout` for
    // some. An offset older than what is kept starts at the oldest byte.
    struct RawRead {
        std::string data;
        std::size_t offset = 0; // of data[0]
        bool exited = false;    // and `data` holds the last of it
    };
    RawRead read_raw(std::size_t from, std::chrono::milliseconds timeout);
    std::size_t raw_end() const; // the offset after the newest byte
    // While a one-shot command has a reader, or is about to, its output waits
    // for the reader instead of being dropped.
    void attach_reader();
    void detach_reader();
    // The first 16 KiB a one-shot command printed.
    std::string head(bool* truncated) const;

    // The exit reached the agent: true for the first caller only. Later
    // notices for it are not sent.
    bool claim_report();
    // Suppresses finish notices while a tool call is actively waiting for and
    // about to read this terminal; if it exits and is not claimed before the
    // guard ends, the notice is posted on release.
    class WaitGuard {
    public:
        explicit WaitGuard(Terminal& terminal)
            : terminal_(terminal) {
            terminal_.begin_wait();
        }
        ~WaitGuard() {
            terminal_.end_wait();
        }
        WaitGuard(const WaitGuard&) = delete;
        WaitGuard& operator=(const WaitGuard&) = delete;

    private:
        Terminal& terminal_;
    };
    bool notify() const {
        return notify_;
    }
    bool one_shot() const {
        return one_shot_;
    }

private:
    friend struct TerminalAccess;
    Terminal(long serial, const TerminalSpec& spec, bool interactive);
    void on_bytes(const char* data, std::size_t size);
    void begin_wait();
    void end_wait();
    void post_finish_notice(const std::string& chat, int exit_code);
    void finished(int exit_code);
    void run_backend();
    std::string runtime_text() const;
    std::string notice_text() const;
    std::string notice_key() const;

    const long serial_;
    const std::string command_;
    const std::string description_;
    const long long started_at_ms_;
    const bool interactive_;
    const bool notify_;
    const bool user_shell_;
    const bool one_shot_;
    std::atomic<bool> reported_{false};
    std::atomic<bool> stop_requested_{false};

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::string name_, chat_;
    bool visible_ = false; // listed as a terminal (false while a bash command still runs in the foreground)
    bool running_ = true;
    int waiters_ = 0;
    int exit_code_ = -1;
    Clock::time_point started_ = Clock::now(), ended_{}, last_output_ = Clock::now();
    std::string raw_;           // recent raw bytes for replay
    std::size_t raw_base_ = 0;  // absolute offset of raw_[0]
    std::size_t raw_taken_ = 0; // a one-shot command's reader has everything before this
    int raw_readers_ = 0;
    bool raw_read_ = false; // a reader came
    std::string head_;
    std::string text_;          // recent cleaned text
    std::size_t text_base_ = 0; // absolute offset of text_[0]
    std::size_t read_cursor_ = 0;
    std::unique_ptr<CommandOutput> whole_; // start and end of everything, for bash results
    struct Log;
    std::unique_ptr<Log> log_;

    std::mutex observers_mutex_;
    std::map<int, Observer> observers_;
    int next_observer_ = 1;

    std::unique_ptr<nebula::platform::TerminalBackend> backend_;
    std::thread thread_;
};

namespace terminals {

// Interactive terminal running `spec.command`, or a login shell when empty.
std::shared_ptr<Terminal> open(const TerminalSpec& spec, std::string* error);

// A bash tool command, not listed until moved to the background.
std::shared_ptr<Terminal> start_command(const TerminalSpec& spec, std::string* error);

// What a foreground bash command returns when it finishes (or is stopped).
struct CommandResult {
    std::string output;
    int exit_code = -1;
    bool output_truncated = false;
    std::string log_path;
};
CommandResult command_result(Terminal& terminal);

// Lists the command terminal under a name. False when the chat already has
// the maximum number of running terminals.
bool move_to_background(const std::shared_ptr<Terminal>& terminal, const std::string& preferred_name);

std::shared_ptr<Terminal> find(const std::string& chat, const std::string& name);
std::vector<std::shared_ptr<Terminal>> list(const std::string& chat);
// Forgets an exited terminal (close of a finished one).
void forget(const std::shared_ptr<Terminal>& terminal);
bool has_running(const std::string& chat);
std::size_t running_count(const std::string& chat);
constexpr std::size_t kMaximumRunning = 6;

// Finished terminals reach their chat as session notices
// (runtime/execution/session_notices.hpp).

// Called with the chat's name whenever one of its listed terminals appears,
// exits or leaves the list (the web shows running terminals live).
void set_change_listener(std::function<void(const std::string& chat)> listener);
// The chat's listed terminals for clients: name, command, description,
// started_at_ms, running, exit_code.
json list_json(const std::string& chat);

void rename_chat(const std::string& from, const std::string& to);
void close_chat(const std::string& chat);
void close_all();

std::string duration_text(std::chrono::steady_clock::duration duration);
// How the user can take a terminal over where they are, for the agent to pass
// on; "{name}" is replaced by the terminal's name. Empty (the default) when
// they can't, as in batch runs.
void set_takeover_hint(const std::string& text);
std::string takeover_hint(const std::string& name);
// The name a command's terminal gets: the first program it runs ("seq" for
// `for i in $(seq 1 180); do ...`), "job" when nothing names it.
std::string command_name(const std::string& command);

} // namespace terminals
