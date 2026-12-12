#pragma once

#include "client/runtime_client.hpp"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace tui {

// A terminal in the runtime, followed from its oldest kept byte. `mutex` is
// the owner's screen lock: output is stored and shown under it, so a redraw
// from raw() never shows a piece twice.
class RemoteTerminal {
public:
    using OnOutput = std::function<void(const std::string& bytes)>;
    RemoteTerminal(std::string chat, std::string id, std::mutex& mutex);
    ~RemoteTerminal();
    // Disconnects; on_output is not called again.
    void stop();

    // Connects and waits for what the terminal printed so far, which goes to
    // raw(). on_output gets everything after it.
    void follow(OnOutput on_output);
    // on_output gets everything from the first byte, then an empty string once
    // the terminal has ended. It may block, which makes the terminal wait, so
    // it is called without the mutex; raw() stays empty.
    void play(OnOutput on_output);

    // Call these three with the mutex held.
    const std::string& raw() const {
        return raw_;
    }
    bool running() const {
        return !exited_;
    }
    // The exit event (docs/api.md), once running() is false.
    const nlohmann::json& exit() const {
        return exit_;
    }

    void write(const std::string& bytes);
    void resize(unsigned short rows, unsigned short columns);

private:
    void start(OnOutput on_output, bool play_backlog);
    void read();

    const std::string chat_, id_;
    std::mutex& mutex_;
    std::condition_variable changed_;
    OnOutput on_output_;
    std::string raw_;
    std::size_t next_ = 0;    // the byte to continue from
    std::size_t backlog_ = 0; // bytes printed before following began
    bool play_ = false, live_ = false, exited_ = false, stopping_ = false;
    nlohmann::json exit_;
    std::shared_ptr<nebula::client::RuntimeClient::Stream> stream_;
    std::thread thread_;
};

} // namespace tui
