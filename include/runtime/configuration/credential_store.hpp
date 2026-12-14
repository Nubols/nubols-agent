#pragma once
#include "platform/fs.hpp"
#include "util/file_lock.hpp"
#include "util/json_io.hpp"
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace nebula::runtime {
// Own the credential record from fresh read through refresh/exchange and save.
// Explicit sign-in replacements, refreshes, imports and clears must all use
// the same lock; do not nest a second transaction for the same record.
class CredentialTransaction {
public:
    explicit CredentialTransaction(std::string path)
        : path_(std::move(path))
        , lock_(path_) {
        if (!nebula::platform::restrict_dir_permissions(std::filesystem::path(path_).parent_path()))
            throw std::runtime_error("Cannot protect credential directory");
    }
    nlohmann::json read() const {
        std::error_code error;
        const auto size = std::filesystem::file_size(path_, error);
        if (error == std::errc::no_such_file_or_directory)
            return nlohmann::json::object();
        if (error || size > 1024 * 1024)
            throw std::runtime_error("Cannot read credential record");
        std::ifstream input(path_);
        auto value = nlohmann::json::parse(input, nullptr, false);
        if (!input || !value.is_object())
            throw std::runtime_error("Invalid credential record; sign in again");
        // Never recover an older rotating/revoked token from a JSON backup.
        return value;
    }
    void save(const nlohmann::json& value) const {
        if (!value.is_object() || !json_io::atomic_write_json(path_, value, 2, 0600))
            throw std::runtime_error("Cannot save credentials");
        std::filesystem::remove(path_ + ".bak");
    }
    void clear() const {
        // Recovery backups must not resurrect credentials after logout.
        std::filesystem::remove(path_);
        std::filesystem::remove(path_ + ".bak");
    }

private:
    std::string path_;
    persistence::FileLock lock_;
};
} // namespace nebula::runtime
