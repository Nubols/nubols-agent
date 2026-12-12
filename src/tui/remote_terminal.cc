#include "tui/remote_terminal.hpp"
#include "tui/runtime.hpp"
#include "util/base64.hpp"

namespace tui {

using nebula::client::route;
using Stream = nebula::client::RuntimeClient::Stream;
using json = nlohmann::json;

namespace {
constexpr std::size_t kRawBytes = 256 * 1024; // what the runtime keeps too
} // namespace

RemoteTerminal::RemoteTerminal(std::string chat, std::string id, std::mutex& mutex)
    : chat_(std::move(chat))
    , id_(std::move(id))
    , mutex_(mutex) {}

RemoteTerminal::~RemoteTerminal() {
    stop();
}

void RemoteTerminal::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        if (stream_)
            stream_->stop();
    }
    changed_.notify_all();
    if (thread_.joinable())
        thread_.join();
}

void RemoteTerminal::follow(OnOutput on_output) {
    start(std::move(on_output), false);
}
void RemoteTerminal::play(OnOutput on_output) {
    start(std::move(on_output), true);
}

void RemoteTerminal::start(OnOutput on_output, bool play_backlog) {
    on_output_ = std::move(on_output);
    play_ = play_backlog;
    thread_ = std::thread([this] {
        read();
    });
    if (play_backlog)
        return;
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [&] {
        return live_ || exited_;
    });
}

void RemoteTerminal::read() {
    while (true) {
        std::shared_ptr<Stream> stream;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_ || exited_)
                return;
            stream = stream_ =
                runtime().stream(route({"chat", chat_, "terminals", id_, "stream"}), {{"offset", std::to_string(next_)}});
        }
        std::string problem;
        try {
            stream->run([&](const json& event) {
                const auto type = event.value("type", "");
                if (play_ && type == "terminal_output") {
                    const auto bytes = nebula::util::base64_decode(event.value("data", "")).value_or("");
                    next_ = event.value("offset", next_) + bytes.size(); // only this thread uses it
                    if (!bytes.empty())
                        on_output_(bytes);
                    std::lock_guard<std::mutex> lock(mutex_);
                    return !stopping_;
                }
                std::lock_guard<std::mutex> lock(mutex_);
                if (type == "terminal_start") {
                    backlog_ = event.value("size", std::size_t{0});
                } else if (type == "terminal_output") {
                    const auto bytes = nebula::util::base64_decode(event.value("data", "")).value_or("");
                    next_ = event.value("offset", next_) + bytes.size();
                    raw_ += bytes;
                    if (raw_.size() > kRawBytes + kRawBytes / 4)
                        raw_.erase(0, raw_.size() - kRawBytes);
                    if (live_ && on_output_)
                        on_output_(bytes);
                } else if (type == "terminal_exit") {
                    exit_ = event;
                    exited_ = true;
                }
                live_ = live_ || next_ >= backlog_;
                changed_.notify_all();
                return !stopping_;
            });
        } catch (const nebula::client::RuntimeError& error) {
            problem = error.what();
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (!problem.empty() && !exited_) {
            // The terminal is gone, or the runtime is.
            exit_ = {{"type", "terminal_exit"}, {"exit_code", -1}, {"error", problem}};
            exited_ = true;
            changed_.notify_all();
        }
        if (exited_ || stopping_) {
            lock.unlock();
            if (play_)
                on_output_("");
            return;
        }
        changed_.wait_for(lock, std::chrono::milliseconds(200)); // then reconnect where it stopped
    }
}

void RemoteTerminal::write(const std::string& bytes) {
    try {
        runtime().post(route({"chat", chat_, "terminals", id_, "input"}), {{"data", nebula::util::base64_encode(bytes)}});
    } catch (const nebula::client::RuntimeError&) {
        // It ended while the user typed; the exit event says so.
    }
}

void RemoteTerminal::resize(unsigned short rows, unsigned short columns) {
    if (!rows || !columns)
        return;
    try {
        runtime().post(route({"chat", chat_, "terminals", id_, "size"}), {{"rows", rows}, {"columns", columns}});
    } catch (const nebula::client::RuntimeError&) {
    }
}

} // namespace tui
