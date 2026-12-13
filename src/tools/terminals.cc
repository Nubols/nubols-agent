#include "tools/terminals.hpp"
#include "platform/process.hpp"
#include "runtime/execution/session_notices.hpp"
#include "security/security_mode.hpp"
#include "session/session.hpp"
#include "util/debug_log.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <set>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kRawReplayBytes = 256 * 1024;
constexpr std::size_t kHeadBytes = 16 * 1024;
constexpr auto kReaderGrace = std::chrono::seconds(5); // for a one-shot command's first reader
constexpr std::size_t kTextBytes = 4 * 1024 * 1024;
constexpr std::size_t kMaximumLogBytes = 64 * 1024 * 1024;
constexpr std::size_t kKeptFinished = 8;                  // finished terminals listed per chat
constexpr auto kFinishedListed = std::chrono::minutes(5); // then they leave the list; logs stay
constexpr auto kReaperDeadline = std::chrono::seconds(3);

std::mutex registry_mutex;
std::vector<std::shared_ptr<Terminal>> registry; // listed terminals
std::atomic<long> next_serial{1};

std::mutex listener_mutex;
std::function<void(const std::string&)> change_listener;

// Not with registry_mutex held: the listener lists the chat's terminals.
void changed(const std::string& chat) {
    std::function<void(const std::string&)> listener;
    {
        std::lock_guard<std::mutex> lock(listener_mutex);
        listener = change_listener;
    }
    if (listener && !chat.empty())
        listener(chat);
}

std::string slug(const std::string& text) {
    std::string out;
    for (const unsigned char ch : text) {
        if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.')
            out += static_cast<char>(std::tolower(ch));
        else if (!out.empty() && out.back() != '-')
            out += '-';
        if (out.size() >= 24)
            break;
    }
    while (!out.empty() && (out.back() == '-' || out.back() == '.'))
        out.pop_back();
    return out;
}

// The first program a command runs, which says what it is: "make", "pytest",
// "seq" for `for i in $(seq 1 180); do ...`. Only words in command position
// count (line start, after ; && || | ( $( do then else). Shell keywords, loop
// headers, assignments, wrappers (env, sudo, nohup...) and their options are
// skipped; builtins like echo or sleep are used only when nothing better runs.
std::string name_from_command(const std::string& command) {
    static const std::set<std::string> keywords = {"while", "until",    "if",   "then", "else", "elif", "fi", "do", "done", "case",
                                                   "esac",  "function", "time", "!",    "{",    "}",    "[[", "]]", "in"};
    static const std::set<std::string> wrappers = {"env",     "sudo", "nohup",   "exec",   "command",
                                                   "builtin", "nice", "timeout", "stdbuf", "xargs"};
    static const std::set<std::string> builtins = {"echo", "printf", "sleep", "true",   "false", "cd",  "test",  "[",
                                                   "read", "wait",   "trap",  "export", "local", "set", "unset", "source",
                                                   ".",    "eval",   "exit",  "return", "shift", "let"};
    // Tokens; an empty token marks a separator that starts a new command.
    std::vector<std::string> tokens;
    std::string word;
    char quote = 0;
    auto flush = [&] {
        if (!word.empty())
            tokens.push_back(word);
        word.clear();
    };
    for (size_t i = 0; i < command.size(); ++i) {
        const char ch = command[i];
        if (quote) {
            if (ch == quote)
                quote = 0;
            else
                word += ch;
            continue;
        }
        if (ch == '\'' || ch == '"') {
            quote = ch;
        } else if (std::isspace(static_cast<unsigned char>(ch))) {
            flush();
        } else if (std::strchr(";&|()`", ch) || (ch == '$' && i + 1 < command.size() && command[i + 1] == '(')) {
            flush();
            tokens.emplace_back(); // separator
        } else {
            word += ch;
        }
    }
    flush();

    bool at_command = true, loop_header = false, after_wrapper = false;
    std::string fallback;
    for (const auto& token : tokens) {
        if (token.empty()) {
            at_command = true;
            loop_header = false;
            continue;
        }
        if (loop_header) { // for NAME in WORDS; do
            if (token == "do") {
                loop_header = false;
                at_command = true;
            }
            continue;
        }
        if (!at_command)
            continue;
        if (token == "for" || token == "select") {
            loop_header = true;
            continue;
        }
        if (keywords.count(token))
            continue; // the next word is a command again
        const bool assignment = token.find('=') != std::string::npos && token[0] != '=';
        const bool option_or_number = token[0] == '-' || std::all_of(token.begin(), token.end(), [](unsigned char ch) {
                                          return std::isdigit(ch) || ch == '.';
                                      });
        if (assignment || (after_wrapper && option_or_number))
            continue;
        if (wrappers.count(token)) {
            after_wrapper = true;
            continue;
        }
        after_wrapper = false;
        at_command = false;
        const auto name = slug(std::filesystem::path(token).filename().string());
        if (name.empty())
            continue;
        if (builtins.count(token)) {
            if (fallback.empty())
                fallback = name;
            continue;
        }
        return name;
    }
    return fallback.empty() ? "job" : fallback;
}

// Unique among the chat's listed terminals; registry_mutex held.
std::string unique_name(const std::string& chat, std::string preferred) {
    preferred = slug(preferred);
    if (preferred.empty())
        preferred = "terminal";
    auto taken = [&](const std::string& name) {
        return std::any_of(registry.begin(), registry.end(), [&](const auto& terminal) {
            return terminal->chat() == chat && terminal->name() == name;
        });
    };
    if (!taken(preferred))
        return preferred;
    for (int suffix = 2;; ++suffix)
        if (!taken(preferred + "-" + std::to_string(suffix)))
            return preferred + "-" + std::to_string(suffix);
}

// registry_mutex held. Finished terminals leave the list five minutes after
// they exit (their full output stays in the log), and at most eight stay.
void prune_finished(const std::string& chat) {
    const auto now = Clock::now();
    registry.erase(std::remove_if(registry.begin(), registry.end(),
                                  [&](const auto& terminal) {
                                      const auto ended = terminal->ended_at();
                                      return ended && now - *ended > kFinishedListed;
                                  }),
                   registry.end());
    std::vector<std::shared_ptr<Terminal>> finished;
    for (const auto& terminal : registry)
        if (terminal->chat() == chat && !terminal->running())
            finished.push_back(terminal);
    while (finished.size() > kKeptFinished) {
        registry.erase(std::remove(registry.begin(), registry.end(), finished.front()), registry.end());
        finished.erase(finished.begin());
    }
}

[[noreturn]] void exec_in_child(const TerminalSpec& spec, const char* shell_flags, const char* term) {
    if (!spec.working_directory.empty() && chdir(spec.working_directory.c_str()) != 0) {
        const std::string message = "cannot enter session directory: " + spec.working_directory + "\n";
        (void)!write(STDERR_FILENO, message.data(), message.size());
        _exit(126);
    }
    if (spec.security_mode == SecurityMode::Sandbox) {
        std::string error;
        const std::string root = spec.workspace_root.empty() ? spec.working_directory : spec.workspace_root;
        if (root.empty() || !apply_workspace_sandbox(root, &error)) {
            const std::string message = "sandbox setup failed: " + error + "\n";
            (void)!write(STDERR_FILENO, message.data(), message.size());
            _exit(126);
        }
    }
    if (spec.one_shot)
        execlp("env", "env", term, "COLORTERM=truecolor", "bash", "-lc", spec.command.c_str(), static_cast<char*>(nullptr));
    // Nothing should stop to page output nobody is looking at. `env` sets
    // these without allocating in this forked child.
    if (spec.command.empty())
        execlp("env", "env", "PAGER=cat", "GIT_PAGER=cat", term, "bash", "--login", "-i", static_cast<char*>(nullptr));
    else
        execlp("env", "env", "PAGER=cat", "GIT_PAGER=cat", term, "bash", shell_flags, spec.command.c_str(),
               static_cast<char*>(nullptr));
    _exit(127);
}

} // namespace

// ── Full log ─────────────────────────────────────────────────────────────────

// The cleaned full output, kept beside the session so the agent can search
// it. NUBOLS_COMMAND_LOGS=0 turns logs off.
struct Terminal::Log {
    int fd = -1;
    std::string path;
    std::size_t written = 0;
    bool full = false;

    Log() {
        const char* setting = std::getenv("NUBOLS_COMMAND_LOGS");
        if (setting && std::string(setting) == "0")
            return;
        static std::once_flag swept;
        std::call_once(swept, [] {
            sweep_command_logs();
        });
        std::error_code error;
        const auto directory = std::filesystem::path(command_log_directory());
        std::filesystem::create_directories(directory, error);
        if (error)
            return;
        std::filesystem::permissions(directory, std::filesystem::perms::owner_all, error);
        std::string pattern = (directory / "command-XXXXXX").string();
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        fd = mkstemp(name.data()); // created 0600
        if (fd >= 0) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            path = name.data();
        }
    }
    ~Log() {
        if (fd >= 0)
            close(fd);
    }
    void write_all(const char* data, std::size_t count) {
        if (fd < 0 || full)
            return;
        if (written + count > kMaximumLogBytes) {
            count = kMaximumLogBytes - written;
            full = true;
        }
        std::size_t offset = 0;
        while (offset < count) {
            const ssize_t result = ::write(fd, data + offset, count - offset);
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0)
                break;
            offset += static_cast<std::size_t>(result);
        }
        written += offset;
        if (full) {
            static constexpr char kNote[] = "\n[log stopped at 64 MiB]\n";
            (void)!::write(fd, kNote, sizeof(kNote) - 1);
        }
    }
    void discard() {
        if (fd >= 0)
            close(fd);
        fd = -1;
        if (!path.empty())
            unlink(path.c_str());
        path.clear();
    }
};

// ── Terminal ─────────────────────────────────────────────────────────────────

Terminal::Terminal(long serial, const TerminalSpec& spec, bool interactive)
    : serial_(serial)
    , command_(spec.command)
    , description_(spec.description)
    , started_at_ms_(
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())
    , interactive_(interactive)
    , notify_(spec.notify)
    , one_shot_(spec.one_shot)
    , chat_(spec.chat)
    , log_(std::make_unique<Log>()) {
    if (one_shot_)
        log_->discard();
    whole_ = std::make_unique<CommandOutput>([this](const char* data, std::size_t size) {
        log_->write_all(data, size);
        text_.append(data, size);
        if (text_.size() > kTextBytes) {
            const std::size_t drop = text_.size() - kTextBytes + kTextBytes / 4;
            text_.erase(0, drop);
            text_base_ += drop;
        }
    });
}

Terminal::~Terminal() {
    stop();
    if (thread_.joinable())
        thread_.join();
    if (master_ >= 0)
        close(master_);
}

std::string Terminal::name() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return name_;
}
std::string Terminal::chat() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return chat_;
}
bool Terminal::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}
std::optional<int> Terminal::exit_code() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ ? std::nullopt : std::optional<int>(exit_code_);
}
std::optional<std::chrono::steady_clock::time_point> Terminal::ended_at() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ ? std::nullopt : std::optional<Clock::time_point>(ended_);
}

std::string Terminal::log_path() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return log_->path;
}

void Terminal::on_bytes(const char* data, std::size_t size) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (one_shot_) {
            head_.append(data, std::min(size, kHeadBytes + 1 - std::min(head_.size(), kHeadBytes + 1)));
            // The command waits for a slow reader, as it would for a slow screen.
            while (raw_.size() > kRawReplayBytes && raw_taken_ < raw_base_ + raw_.size() - kRawReplayBytes &&
                   !stop_requested_.load() && (raw_readers_ > 0 || (!raw_read_ && Clock::now() - started_ < kReaderGrace)))
                changed_.wait_for(lock, std::chrono::milliseconds(50));
        }
        raw_.append(data, size);
        if (raw_.size() > kRawReplayBytes + kRawReplayBytes / 4) {
            raw_base_ += raw_.size() - kRawReplayBytes;
            raw_.erase(0, raw_.size() - kRawReplayBytes);
        }
        whole_->feed(data, size);
        last_output_ = Clock::now();
    }
    changed_.notify_all();
    std::lock_guard<std::mutex> lock(observers_mutex_);
    for (auto& [id, observer] : observers_)
        observer(data, size);
}

void Terminal::begin_wait() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++waiters_;
}

void Terminal::end_wait() {
    bool announce = false;
    std::string chat;
    int code = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (waiters_ > 0)
            --waiters_;
        if (waiters_ == 0 && !running_ && visible_ && notify_ && !reported_.load()) {
            announce = true;
            chat = chat_;
            code = exit_code_;
        }
    }
    if (announce)
        post_finish_notice(chat, code);
}

void Terminal::post_finish_notice(const std::string& chat, int exit_code) {
    post_session_notice(chat, {{"role", "event"},
                               {"event", "terminal"},
                               {"source", notice_key()},
                               {"terminal", name()},
                               {"exit_code", exit_code},
                               {"ok", exit_code == 0},
                               {"content", notice_text()}});
}

void Terminal::finished(int exit_code) {
    bool announce = false, listed = false;
    std::string chat, terminal_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        whole_->finish();
        running_ = false;
        exit_code_ = exit_code;
        ended_ = Clock::now();
        announce = visible_ && notify_ && !reported_.load() && waiters_ == 0;
        listed = visible_;
        chat = chat_;
        terminal_name = name_;
    }
    changed_.notify_all();
    if (listed) {
        nebula::debug::write("terminal.finished",
                             {{"chat", chat}, {"terminal", terminal_name}, {"exit_code", exit_code}, {"notice", announce}});
        changed(chat);
    }
    if (!announce)
        return;
    post_finish_notice(chat, exit_code);
}

std::string Terminal::notice_key() const {
    return "terminal:" + std::to_string(serial_);
}

bool Terminal::claim_report() {
    const bool first = !reported_.exchange(true);
    settle_session_notice(notice_key());
    return first;
}

std::string Terminal::runtime_text() const {
    return terminals::duration_text((running_ ? Clock::now() : ended_) - started_);
}

std::string Terminal::notice_text() const {
    std::lock_guard<std::mutex> lock(mutex_);
    CommandOutput tail;
    // The last ~40 lines are usually enough to see how it ended.
    std::size_t begin = text_.size();
    for (int lines = 0; begin > 0 && lines <= 40;)
        if (text_[--begin] == '\n')
            ++lines;
    const std::string last = text_.substr(begin == 0 ? 0 : begin + 1);
    tail.feed(last.data(), last.size());
    tail.finish();
    std::string out = "Terminal '" + name_ + "' finished: exit " + std::to_string(exit_code_) + " after " + runtime_text() + ", " +
                      std::to_string(whole_->lines()) + " lines of output.";
    if (!command_.empty())
        out += "\nCommand: " + command_;
    std::string lines = tail.preview("");
    while (!lines.empty() && (lines.back() == '\n' || lines.back() == '\r'))
        lines.pop_back();
    out += "\nLast lines:\n" + lines;
    out += "\nRead more with terminal read (it shows output you have not read yet)";
    if (!log_->path.empty())
        out += " or search the full log: " + log_->path;
    out += ".";
    return out;
}

Terminal::Mark Terminal::mark() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {text_base_ + text_.size(), Clock::now()};
}

Terminal::Mark Terminal::start_mark() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {0, started_};
}

Terminal::Waited Terminal::wait(const std::optional<std::regex>& until, std::chrono::milliseconds timeout,
                                std::optional<std::chrono::milliseconds> quiet, std::atomic<bool>* stop,
                                std::optional<Mark> since_mark) {
    Waited result;
    const auto deadline = Clock::now() + timeout;
    std::unique_lock<std::mutex> lock(mutex_);
    const std::size_t from = since_mark ? since_mark->offset : text_base_ + text_.size();
    const auto since = since_mark ? since_mark->time : Clock::now();
    while (true) {
        if (!running_) {
            result.exited = true;
            return result;
        }
        if (until) {
            const std::size_t start = from > text_base_ ? from - text_base_ : 0;
            // The unfinished line counts once something new arrived: before
            // that it is still the prompt the input was typed at.
            const std::string fresh =
                text_.substr(std::min(start, text_.size())) + (last_output_ > since ? whole_->pending_line() : std::string());
            if (std::regex_search(fresh, *until)) {
                result.matched = true;
                return result;
            }
        }
        const auto now = Clock::now();
        if (quiet && last_output_ > since && now - last_output_ >= *quiet) {
            result.quiet = true;
            return result;
        }
        if (stop && stop->load()) {
            result.cancelled = true;
            return result;
        }
        if (now >= deadline) {
            result.timed_out = true;
            return result;
        }
        changed_.wait_for(lock, std::min<Clock::duration>(std::chrono::milliseconds(100), deadline - now));
    }
}

json Terminal::read_new() {
    std::unique_lock<std::mutex> lock(mutex_);
    const std::size_t end = text_base_ + text_.size();
    json out = {{"terminal", name_}, {"running", running_}};
    std::string segment;
    if (read_cursor_ < text_base_) {
        out["skipped_bytes"] = text_base_ - read_cursor_;
        read_cursor_ = text_base_;
    }
    segment = text_.substr(read_cursor_ - text_base_);
    read_cursor_ = end;
    CommandOutput preview;
    preview.feed(segment.data(), segment.size());
    preview.finish();
    std::string text = preview.preview(log_->path.empty() ? "" : "the full output is in log_path");
    // The unfinished last line: a prompt waiting for input, or a progress line.
    const std::string& pending = whole_->pending_line();
    if (running_ && !pending.empty())
        text += pending;
    out["output"] = json::parse(json(text).dump(-1, ' ', false, json::error_handler_t::replace));
    if (!log_->path.empty())
        out["log_path"] = log_->path;
    out["runtime"] = runtime_text();
    const bool exited = !running_;
    if (exited)
        out["exit_code"] = exit_code_;
    lock.unlock();
    if (exited)
        claim_report();
    return out;
}

bool Terminal::program_in_foreground() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!interactive_ || !running_ || master_ < 0)
        return false;
    // The shell leads the terminal's session; anything else in the
    // foreground is a program it is running.
    const pid_t foreground = tcgetpgrp(master_);
    return foreground > 0 && foreground != child_;
}

bool Terminal::write_input(const std::string& bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!interactive_ || !running_ || master_ < 0)
        return false;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t written = ::write(master_, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && (errno == EINTR || errno == EAGAIN)) {
            pollfd ready{master_, POLLOUT, 0};
            poll(&ready, 1, 100);
            continue;
        }
        if (written <= 0)
            return false;
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

void Terminal::resize(unsigned short rows, unsigned short columns) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (master_ < 0 || rows == 0 || columns == 0)
        return;
    winsize size{};
    size.ws_row = rows;
    size.ws_col = columns;
    ioctl(master_, TIOCSWINSZ, &size);
}

void Terminal::interrupt() {
    if (!interactive_) {
        stop();
        return;
    }
    write_input("\x03");
}

void Terminal::stop() {
    stop_requested_.store(true);
    changed_.notify_all();
}

int Terminal::add_observer(Observer observer) {
    std::lock_guard<std::mutex> lock(observers_mutex_);
    const int id = next_observer_++;
    observers_[id] = std::move(observer);
    return id;
}
void Terminal::remove_observer(int id) {
    std::lock_guard<std::mutex> lock(observers_mutex_);
    observers_.erase(id);
}
std::string Terminal::raw_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return raw_;
}

Terminal::RawRead Terminal::read_raw(std::size_t from, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    raw_taken_ = std::max(raw_taken_, std::min(from, raw_base_ + raw_.size()));
    changed_.notify_all();
    changed_.wait_for(lock, timeout, [&] {
        return !running_ || raw_base_ + raw_.size() > from;
    });
    const auto begin = std::clamp(from, raw_base_, raw_base_ + raw_.size());
    return {raw_.substr(begin - raw_base_), begin, !running_};
}
std::size_t Terminal::raw_end() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return raw_base_ + raw_.size();
}
void Terminal::attach_reader() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++raw_readers_;
    raw_read_ = true;
}
void Terminal::detach_reader() {
    std::lock_guard<std::mutex> lock(mutex_);
    --raw_readers_;
    changed_.notify_all();
}
std::string Terminal::head(bool* truncated) const {
    std::lock_guard<std::mutex> lock(mutex_);
    *truncated = head_.size() > kHeadBytes;
    return head_.substr(0, kHeadBytes);
}

void Terminal::run_pty() {
    std::array<char, 4096> buffer{};
    int status = 0;
    bool exited = false;
    auto stop_sent = Clock::time_point{};
    while (!exited) {
        pollfd ready{master_, POLLIN, 0};
        if (poll(&ready, 1, 50) > 0 && (ready.revents & (POLLIN | POLLHUP | POLLERR))) {
            const ssize_t count = read(master_, buffer.data(), buffer.size());
            if (count > 0)
                on_bytes(buffer.data(), static_cast<std::size_t>(count));
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(20)); // hung up, not yet reaped
        }
        const pid_t waited = waitpid(child_, &status, WNOHANG);
        exited = waited == child_ || (waited < 0 && errno == ECHILD);
        if (!exited && stop_requested_.load()) {
            const auto now = Clock::now();
            if (stop_sent == Clock::time_point{}) {
                stop_sent = now;
                kill(-child_, SIGHUP);
                kill(-child_, SIGTERM);
            } else if (now - stop_sent >= std::chrono::milliseconds(500)) {
                kill(-child_, SIGKILL);
            }
        }
    }
    // Output written just before exiting.
    for (int quiet = 0; quiet < 3;) {
        pollfd ready{master_, POLLIN, 0};
        if (poll(&ready, 1, 30) <= 0) {
            ++quiet;
            continue;
        }
        const ssize_t count = read(master_, buffer.data(), buffer.size());
        if (count <= 0)
            break;
        on_bytes(buffer.data(), static_cast<std::size_t>(count));
    }
    kill(-child_, SIGHUP); // what the program left behind in its session
    finished(WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
}

void Terminal::run_command() {
    std::array<char, 4096> buffer{};
    auto drain = [&] {
        for (int batches = 0; batches < 16; ++batches) {
            const ssize_t count = read(pipe_, buffer.data(), buffer.size());
            if (count > 0) {
                on_bytes(buffer.data(), static_cast<std::size_t>(count));
                continue;
            }
            if (count < 0 && errno == EINTR)
                continue;
            break;
        }
    };
    auto termination_started = Clock::time_point{};
    bool child_exited = false, owner_exited = false, stopped = false;
    int status = 0;
    while (true) {
        drain();
        if (!child_exited)
            child_exited = command_owner_status(owner_, status);
        if (!owner_exited) {
            int owner_status = 0;
            const auto waited = waitpid(owner_pid_, &owner_status, WNOHANG);
            owner_exited = waited == owner_pid_ || (waited < 0 && errno == ECHILD);
        }
        const auto now = Clock::now();
        if (termination_started == Clock::time_point{}) {
            if (child_exited)
                break;
            if (stop_requested_.load()) {
                stopped = true;
                termination_started = now;
                stop_command_owner(owner_);
            }
        } else if (owner_exited || now - termination_started >= kReaperDeadline) {
            break;
        }
        pollfd descriptor{pipe_, POLLIN | POLLHUP, 0};
        const int polled = poll(&descriptor, 1, 50);
        if (polled > 0 && (descriptor.revents & POLLHUP) && !(descriptor.revents & POLLIN))
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!owner_exited) {
        retain_command_owner(owner_); // still reaping leftovers; runtime shutdown joins it
    } else {
        if (owner_.lifetime_fd >= 0)
            close(owner_.lifetime_fd);
        if (owner_.status_fd >= 0)
            close(owner_.status_fd);
    }
    drain();
    close(pipe_);
    pipe_ = -1;
    int code = -1;
    if (stopped)
        code = 130;
    else if (child_exited && WIFEXITED(status))
        code = WEXITSTATUS(status);
    else if (child_exited && WIFSIGNALED(status))
        code = 128 + WTERMSIG(status);
    finished(code);
}

struct TerminalAccess {
    static std::shared_ptr<Terminal> make(const TerminalSpec& spec, bool interactive) {
        return std::shared_ptr<Terminal>(new Terminal(next_serial++, spec, interactive));
    }
    static void set_visible(Terminal& terminal, const std::string& name) {
        std::lock_guard<std::mutex> lock(terminal.mutex_);
        terminal.name_ = name;
        terminal.visible_ = true;
        // Output shown in the bash result is not shown again by the first read.
        terminal.read_cursor_ = terminal.text_base_ + terminal.text_.size();
    }
    static void set_chat(Terminal& terminal, const std::string& chat) {
        std::lock_guard<std::mutex> lock(terminal.mutex_);
        terminal.chat_ = chat;
    }
    static void read_from_start(Terminal& terminal) {
        std::lock_guard<std::mutex> lock(terminal.mutex_);
        terminal.read_cursor_ = 0;
    }
    static terminals::CommandResult command_result(Terminal& terminal) {
        terminals::CommandResult result;
        std::lock_guard<std::mutex> lock(terminal.mutex_);
        result.output_truncated = terminal.whole_->truncated();
        if (!result.output_truncated && !terminal.running_ && !terminal.visible_)
            terminal.log_->discard();
        result.log_path = terminal.log_->path;
        result.output = terminal.whole_->preview(result.log_path.empty() ? "" : "the full output is in log_path");
        if (terminal.running_)
            result.output += terminal.whole_->pending_line();
        result.exit_code = terminal.running_ ? -1 : terminal.exit_code_;
        return result;
    }

    static bool start_pty(Terminal& terminal, const TerminalSpec& spec, std::string* error) {
        const int master = posix_openpt(O_RDWR | O_NOCTTY);
        char name[256];
        if (master < 0 || grantpt(master) || unlockpt(master) || ptsname_r(master, name, sizeof(name))) {
            if (master >= 0)
                close(master);
            *error = "cannot allocate a terminal";
            return false;
        }
        fcntl(master, F_SETFD, FD_CLOEXEC);
        const int slave = open(name, O_RDWR | O_NOCTTY);
        if (slave < 0) {
            close(master);
            *error = "cannot open a terminal";
            return false;
        }
        winsize size{};
        size.ws_row = spec.rows;
        size.ws_col = spec.columns;
        ioctl(slave, TIOCSWINSZ, &size);
#ifdef IUTF8
        // Backspace removes whole characters, as in the user's own terminal.
        if (termios mode{}; spec.one_shot && tcgetattr(slave, &mode) == 0) {
            mode.c_iflag |= IUTF8;
            tcsetattr(slave, TCSANOW, &mode);
        }
#endif
        // A program leaves a shell behind when it ends, so the terminal can
        // still be used and taken over. Built before fork: the child does not
        // allocate.
        TerminalSpec child_spec = spec;
        // The subshell is a job of its own, so even a loop of shell builtins
        // shows as a program in the foreground.
        const std::string term = "TERM=" + spec.term;
        if (!child_spec.command.empty() && !spec.one_shot)
            child_spec.command = "(" + child_spec.command + "\n)\nexec bash -i";
        const pid_t child = fork();
        if (child < 0) {
            close(slave);
            close(master);
            *error = "cannot start the terminal";
            return false;
        }
        if (child == 0) {
            close(master);
            if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) < 0)
                _exit(126);
            dup2(slave, STDIN_FILENO);
            dup2(slave, STDOUT_FILENO);
            dup2(slave, STDERR_FILENO);
            if (slave > STDERR_FILENO)
                close(slave);
            for (const int sig : {SIGINT, SIGTERM, SIGHUP, SIGPIPE, SIGQUIT, SIGCHLD})
                signal(sig, SIG_DFL);
            sigset_t none;
            sigemptyset(&none);
            sigprocmask(SIG_SETMASK, &none, nullptr);
            nebula::platform::close_descriptors_except(STDERR_FILENO, STDERR_FILENO); // keep 0-2
            // Login and interactive: the user's profile and .bashrc set up
            // tools (modules, nvm, EDA environments) as in their own terminal.
            exec_in_child(child_spec, "-lic", term.c_str());
        }
        close(slave);
        terminal.master_ = master;
        terminal.child_ = child;
        terminal.thread_ = std::thread([&terminal] {
            terminal.run_pty();
        });
        return true;
    }

    static bool start_command(Terminal& terminal, const TerminalSpec& spec, std::string* error) {
        int output[2];
        if (pipe(output) != 0) {
            *error = "pipe failed";
            return false;
        }
        CommandOwner owner;
        const pid_t pid = fork_command_owner(owner, output[0], output[1]);
        if (pid < 0) {
            close(output[0]);
            close(output[1]);
            *error = "fork failed";
            return false;
        }
        if (pid == 0) {
            // Command terminals take no input: reading gets end of file, not
            // what the user types to the runtime.
            close(STDIN_FILENO);
            if (open("/dev/null", O_RDONLY) != STDIN_FILENO)
                _exit(126);
            dup2(output[1], STDOUT_FILENO);
            dup2(output[1], STDERR_FILENO);
            close(output[0]);
            close(output[1]);
            exec_in_child(spec, "-lc", "TERM=dumb");
        }
        close(output[1]);
        const int flags = fcntl(output[0], F_GETFL, 0);
        if (flags < 0 || fcntl(output[0], F_SETFL, flags | O_NONBLOCK) != 0) {
            shutdown_command_owner(owner);
            close(output[0]);
            *error = "cannot monitor command output";
            return false;
        }
        fcntl(output[0], F_SETFD, FD_CLOEXEC);
        terminal.owner_ = owner;
        terminal.owner_pid_ = pid;
        terminal.pipe_ = output[0];
        terminal.thread_ = std::thread([&terminal] {
            terminal.run_command();
        });
        return true;
    }
};

// ── Registry ─────────────────────────────────────────────────────────────────

namespace terminals {

static std::size_t running_locked(const std::string& chat) {
    return static_cast<std::size_t>(std::count_if(registry.begin(), registry.end(), [&](const auto& terminal) {
        return terminal->chat() == chat && terminal->running();
    }));
}

std::string command_name(const std::string& command) {
    return name_from_command(command);
}

namespace {
std::mutex hint_mutex;
std::string hint_text;
} // namespace

void set_takeover_hint(const std::string& text) {
    std::lock_guard<std::mutex> lock(hint_mutex);
    hint_text = text;
}

std::string takeover_hint(const std::string& name) {
    std::string text;
    {
        std::lock_guard<std::mutex> lock(hint_mutex);
        text = hint_text;
    }
    for (std::size_t at; (at = text.find("{name}")) != std::string::npos;)
        text.replace(at, 6, name);
    return text;
}

std::string duration_text(std::chrono::steady_clock::duration duration) {
    const long long seconds = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    if (seconds < 60)
        return std::to_string(seconds) + "s";
    if (seconds < 3600)
        return std::to_string(seconds / 60) + "m " + std::to_string(seconds % 60) + "s";
    return std::to_string(seconds / 3600) + "h " + std::to_string(seconds % 3600 / 60) + "m";
}

std::shared_ptr<Terminal> open(const TerminalSpec& spec, std::string* error) {
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        if (!spec.one_shot && running_locked(spec.chat) >= kMaximumRunning) {
            *error = "this chat already has " + std::to_string(kMaximumRunning) + " running terminals; close one first";
            return nullptr;
        }
    }
    auto terminal = TerminalAccess::make(spec, true);
    if (!TerminalAccess::start_pty(*terminal, spec, error))
        return nullptr;
    if (spec.one_shot)
        return terminal;
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        const std::string preferred = !spec.name.empty()     ? spec.name
                                      : spec.command.empty() ? "shell"
                                                             : name_from_command(spec.command);
        TerminalAccess::set_visible(*terminal, unique_name(spec.chat, preferred));
        // A new terminal's first read shows its start, such as a REPL banner.
        TerminalAccess::read_from_start(*terminal);
        registry.push_back(terminal);
        prune_finished(spec.chat);
    }
    changed(spec.chat);
    return terminal;
}

std::shared_ptr<Terminal> start_command(const TerminalSpec& spec, std::string* error) {
    auto terminal = TerminalAccess::make(spec, false);
    if (!TerminalAccess::start_command(*terminal, spec, error))
        return nullptr;
    return terminal;
}

CommandResult command_result(Terminal& terminal) {
    return TerminalAccess::command_result(terminal);
}

std::size_t running_count(const std::string& chat) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    return running_locked(chat);
}

bool move_to_background(const std::shared_ptr<Terminal>& terminal, const std::string& preferred_name) {
    const std::string chat = terminal->chat();
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        if (chat.empty() || running_locked(chat) >= kMaximumRunning)
            return false;
        // Commands bash moved are numbered per chat: bash-1, bash-2... A number
        // is never reused, so a name in an old notice cannot mean another command.
        static std::map<std::string, int> moved;
        TerminalAccess::set_visible(*terminal, preferred_name.empty() ? unique_name(chat, "bash-" + std::to_string(++moved[chat]))
                                                                      : unique_name(chat, preferred_name));
        registry.push_back(terminal);
        prune_finished(chat);
    }
    nebula::debug::write("terminal.moved_to_background", {{"chat", chat}, {"terminal", terminal->name()}});
    changed(chat);
    return true;
}

std::shared_ptr<Terminal> find(const std::string& chat, const std::string& name) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    prune_finished(chat);
    for (const auto& terminal : registry)
        if (terminal->chat() == chat && terminal->name() == name)
            return terminal;
    return nullptr;
}

std::vector<std::shared_ptr<Terminal>> list(const std::string& chat) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    prune_finished(chat);
    std::vector<std::shared_ptr<Terminal>> out;
    for (const auto& terminal : registry)
        if (terminal->chat() == chat)
            out.push_back(terminal);
    return out;
}

void forget(const std::shared_ptr<Terminal>& terminal) {
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        registry.erase(std::remove(registry.begin(), registry.end(), terminal), registry.end());
    }
    changed(terminal->chat());
}

void set_change_listener(std::function<void(const std::string& chat)> listener) {
    std::lock_guard<std::mutex> lock(listener_mutex);
    change_listener = std::move(listener);
}

json list_json(const std::string& chat) {
    json out = json::array();
    for (const auto& terminal : list(chat)) {
        json item = {{"name", terminal->name()},
                     {"command", terminal->command()},
                     {"interactive", terminal->interactive()},
                     {"started_at_ms", terminal->started_at_ms()},
                     {"running", terminal->running()}};
        if (!terminal->description().empty())
            item["description"] = terminal->description();
        if (const auto code = terminal->exit_code())
            item["exit_code"] = *code;
        out.push_back(std::move(item));
    }
    return out;
}

bool has_running(const std::string& chat) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    return std::any_of(registry.begin(), registry.end(), [&](const auto& terminal) {
        return terminal->chat() == chat && terminal->running() && terminal->notify();
    });
}

void rename_chat(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    for (const auto& terminal : registry)
        if (terminal->chat() == from)
            TerminalAccess::set_chat(*terminal, to);
}

void close_chat(const std::string& chat) {
    std::vector<std::shared_ptr<Terminal>> closing;
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        for (const auto& terminal : registry)
            if (terminal->chat() == chat)
                closing.push_back(terminal);
        registry.erase(std::remove_if(registry.begin(), registry.end(),
                                      [&](const auto& terminal) {
                                          return terminal->chat() == chat;
                                      }),
                       registry.end());
    }
    for (const auto& terminal : closing) {
        terminal->claim_report(); // the chat is gone; nobody to tell
        terminal->stop();
    }
}

void close_all() {
    set_change_listener(nullptr); // shutting down: nobody to tell
    std::vector<std::shared_ptr<Terminal>> closing;
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        closing.swap(registry);
    }
    for (const auto& terminal : closing) {
        terminal->claim_report();
        terminal->stop();
    }
    closing.clear(); // destructors join each monitor thread
}

} // namespace terminals
