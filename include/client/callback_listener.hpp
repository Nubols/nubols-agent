#pragma once

#include <memory>
#include <optional>
#include <string>

// Where a browser returns after a sign-in: one page on this computer that
// waits for the answer to one login.
namespace nebula::client {

class CallbackListener {
public:
    // Throws std::runtime_error when no port can be opened.
    CallbackListener();
    ~CallbackListener();
    std::string url() const;

    struct Answer {
        std::string code;
        bool refused = false; // the authorization server reported an error
    };
    // Accepts the answer that carries this state, from now on.
    void expect(const std::string& state);
    std::optional<Answer> answer() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nebula::client
