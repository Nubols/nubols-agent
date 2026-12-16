#pragma once

#include <memory>
#include <string>

// The Runtime API for one frontend on this computer: a Unix socket in a
// directory only its owner can enter, with a token made for this run. It opens
// no port, writes no token file and accepts no browser origin.
namespace nebula::http {

class PrivateListener {
public:
    // Throws std::runtime_error when the socket cannot be opened.
    PrivateListener();
    ~PrivateListener(); // stops answering and removes the socket
    const std::string& socket_path() const;
    const std::string& host() const;
    int port() const;
    const std::string& token() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nebula::http
