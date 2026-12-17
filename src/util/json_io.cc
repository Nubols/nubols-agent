#include "util/json_io.hpp"
#include "platform/fs.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <ostream>
#include <streambuf>
#include <string>

namespace fs = std::filesystem;

namespace nebula::json_io {
namespace {

bool parse_file(const std::string& path, json& out) {
    std::ifstream f(path);
    if (!f.is_open())
        return false;
    try {
        out = json::parse(f, nullptr, false);
    } catch (const std::ios_base::failure&) {
        return false;
    }
    return !out.is_discarded();
}

void backup_valid_json(const std::string& path) {
    std::error_code ec;
    if (!fs::exists(path, ec))
        return;
    json existing;
    if (!parse_file(path, existing))
        return;
    fs::copy_file(path, path + ".bak", fs::copy_options::overwrite_existing, ec);
}

// Serialize into a small buffered sink instead of building a second
// history-sized string. The underlying handle is flushed before atomic rename.
class CallbackBuffer final : public std::streambuf {
public:
    using WriteFn = std::function<bool(const char*, std::size_t)>;
    explicit CallbackBuffer(const WriteFn& write_fn)
        : write_fn_(write_fn) {
        setp(buffer_.data(), buffer_.data() + buffer_.size());
    }

protected:
    int sync() override {
        const auto size = static_cast<std::size_t>(pptr() - pbase());
        if (size && !write_fn_(pbase(), size))
            return -1;
        setp(buffer_.data(), buffer_.data() + buffer_.size());
        return 0;
    }
    int_type overflow(int_type ch) override {
        if (sync() != 0)
            return traits_type::eof();
        if (!traits_type::eq_int_type(ch, traits_type::eof())) {
            *pptr() = traits_type::to_char_type(ch);
            pbump(1);
        }
        return traits_type::not_eof(ch);
    }

private:
    const WriteFn& write_fn_;
    std::array<char, 16 * 1024> buffer_;
};

} // namespace

json load_json(const std::string& path, const json& fallback) {
    std::error_code ec;
    if (!fs::exists(path, ec))
        return fallback;

    json doc;
    if (parse_file(path, doc))
        return doc;

    if (parse_file(path + ".bak", doc)) {
        std::cerr << "[state] invalid JSON in " << path << "; recovered from " << path << ".bak\n";
        return doc;
    }

    std::cerr << "[state] invalid JSON in " << path << "; no valid backup, using a safe empty value\n";

    return fallback;
}

json load_object(const std::string& path) {
    json doc = load_json(path, json::object());
    return doc.is_object() ? doc : json::object();
}

json load_array(const std::string& path) {
    json doc = load_json(path, json::array());
    return doc.is_array() ? doc : json::array();
}

bool atomic_write_json(const std::string& path, const json& value, int indent, int permissions) {
    return nebula::platform::atomic_write_file(
        path,
        [&value, indent](const std::function<bool(const char*, std::size_t)>& sink) {
            CallbackBuffer buffer(sink);
            std::ostream output(&buffer);
            // operator<< uses strict UTF-8 handling; retain atomic_write_json's
            // existing replacement policy via the bundled serializer adapter.
            nlohmann::detail::serializer<json> serializer(nlohmann::detail::output_adapter<char>(output), ' ',
                                                          json::error_handler_t::replace);
            serializer.dump(value, indent >= 0, false, indent >= 0 ? static_cast<unsigned>(indent) : 0);
            output.put('\n');
            output.flush();
            return output.good();
        },
        permissions,
        [&path]() {
            backup_valid_json(path);
        });
}

} // namespace nebula::json_io
