#include "util/json.hpp"
#include "yyjson.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <istream>
#include <limits>
#include <ostream>

namespace nebula {

Json::exception::exception(const char* kind, int id_, const std::string& text)
    : id(id_)
    , text_("[json.exception." + std::string(kind) + "." + std::to_string(id_) + "] " + text) {}

namespace {
bool before(const std::unique_ptr<Json::Member>& member, std::string_view key) {
    return std::string_view(member->key) < key;
}
bool sorted_before(const std::unique_ptr<Json::Member>& left, const std::unique_ptr<Json::Member>& right) {
    return left->key < right->key;
}
bool is_pair(const JsonRef& element) {
    return (*element).is_array() && (*element).size() == 2 && (*element)[0].is_string();
}
} // namespace

// ── Construction and lifetime ───────────────────────────────────────────────

Json::Json(const Json& other)
    : type_(other.type_) {
    switch (type_) {
    case Type::string:
        data_.string = new std::string(*other.data_.string);
        break;
    case Type::array:
        data_.array = new array_t(*other.data_.array);
        break;
    case Type::object: {
        auto copy = std::make_unique<object_t>();
        copy->reserve(other.data_.object->size());
        for (const auto& member : *other.data_.object)
            copy->push_back(std::unique_ptr<Member>(new Member{member->key, member->value}));
        data_.object = copy.release();
        break;
    }
    default:
        data_ = other.data_;
    }
}

Json::Json(std::initializer_list<JsonRef> init) {
    *this = std::all_of(init.begin(), init.end(), is_pair) ? object(init) : array(init);
}

void Json::destroy() noexcept {
    if (type_ == Type::string)
        delete data_.string;
    else if (type_ == Type::array)
        delete data_.array;
    else
        delete data_.object;
}

Json Json::array() {
    Json result;
    result.data_.array = new array_t();
    result.type_ = Type::array;
    return result;
}

Json Json::array(std::initializer_list<JsonRef> init) {
    Json result = array();
    result.data_.array->reserve(init.size());
    for (const JsonRef& element : init)
        result.data_.array->push_back(element.take());
    return result;
}

Json Json::object() {
    Json result;
    result.data_.object = new object_t();
    result.type_ = Type::object;
    return result;
}

Json Json::object(std::initializer_list<JsonRef> init) {
    if (!std::all_of(init.begin(), init.end(), is_pair))
        throw type_error(301, "cannot create object from initializer list");
    Json result = object();
    result.data_.object->reserve(init.size());
    for (const JsonRef& element : init) {
        Json pair = element.take();
        // As before, the first of two equal keys in a brace list stays.
        result.emplace(*pair[0].data_.string, std::move(pair[1]));
    }
    return result;
}

const char* Json::type_name() const noexcept {
    switch (type_) {
    case Type::null:
        return "null";
    case Type::boolean:
        return "boolean";
    case Type::string:
        return "string";
    case Type::array:
        return "array";
    case Type::object:
        return "object";
    case Type::discarded:
        return "discarded";
    default:
        return "number";
    }
}

void Json::fail_type(int id, const char* text) const {
    throw type_error(id, std::string(text) + type_name());
}

const std::string& Json::text() const {
    if (type_ != Type::string)
        fail_type(302, "type must be string, but is ");
    return *data_.string;
}

bool Json::truth() const {
    if (type_ != Type::boolean)
        fail_type(302, "type must be boolean, but is ");
    return data_.boolean;
}

// ── Access ──────────────────────────────────────────────────────────────────

std::size_t Json::position(std::string_view key) const noexcept {
    const auto& members = *data_.object;
    // Most objects are built in key order, so look at the end first.
    if (members.empty() || std::string_view(members.back()->key) < key)
        return members.size();
    return static_cast<std::size_t>(std::lower_bound(members.begin(), members.end(), key, before) - members.begin());
}

const Json* Json::lookup(std::string_view key) const noexcept {
    if (type_ != Type::object)
        return nullptr;
    const std::size_t index = position(key);
    const auto& members = *data_.object;
    return index < members.size() && members[index]->key == key ? &members[index]->value : nullptr;
}

const Json& Json::at(std::string_view key) const {
    if (type_ != Type::object)
        fail_type(304, "cannot use at() with ");
    if (const Json* found = lookup(key))
        return *found;
    throw out_of_range(403, "key '" + std::string(key) + "' not found");
}
Json& Json::at(std::string_view key) {
    return const_cast<Json&>(static_cast<const Json&>(*this).at(key));
}
const Json& Json::at(std::size_t index) const {
    if (type_ != Type::array)
        fail_type(304, "cannot use at() with ");
    if (index >= data_.array->size())
        throw out_of_range(401, "array index " + std::to_string(index) + " is out of range");
    return (*data_.array)[index];
}
Json& Json::at(std::size_t index) {
    return const_cast<Json&>(static_cast<const Json&>(*this).at(index));
}

Json& Json::operator[](std::string_view key) {
    if (type_ == Type::null)
        *this = object();
    if (type_ != Type::object)
        fail_type(305, "cannot use operator[] with a string argument with ");
    auto& members = *data_.object;
    const std::size_t index = position(key);
    if (index == members.size() || members[index]->key != key)
        members.insert(members.begin() + static_cast<std::ptrdiff_t>(index),
                       std::unique_ptr<Member>(new Member{std::string(key), Json()}));
    return members[index]->value;
}
const Json& Json::subscript(std::string_view key) const {
    if (type_ != Type::object)
        fail_type(305, "cannot use operator[] with a string argument with ");
    return at(key);
}
Json& Json::operator[](std::size_t index) {
    if (type_ == Type::null)
        *this = array();
    if (type_ != Type::array)
        fail_type(305, "cannot use operator[] with a numeric argument with ");
    if (index >= data_.array->size())
        data_.array->resize(index + 1);
    return (*data_.array)[index];
}
const Json& Json::operator[](std::size_t index) const {
    if (type_ != Type::array)
        fail_type(305, "cannot use operator[] with a numeric argument with ");
    return at(index);
}

Json Json::value(std::string_view key, std::initializer_list<JsonRef> fallback) const {
    return value(key, Json(fallback));
}

Json::iterator Json::find(std::string_view key) {
    const Json* found = lookup(key);
    return found ? iterator(this, position(key)) : end();
}
Json::const_iterator Json::find(std::string_view key) const {
    const Json* found = lookup(key);
    return found ? const_iterator(this, position(key)) : end();
}

std::size_t Json::size() const noexcept {
    switch (type_) {
    case Type::null:
    case Type::discarded:
        return 0;
    case Type::array:
        return data_.array->size();
    case Type::object:
        return data_.object->size();
    default:
        return 1;
    }
}

Json& Json::front() {
    if (empty())
        throw invalid_iterator(214, "cannot get value");
    return *begin();
}
Json& Json::back() {
    if (empty())
        throw invalid_iterator(214, "cannot get value");
    return *(end() - 1);
}

// ── Changes ─────────────────────────────────────────────────────────────────

void Json::clear() noexcept {
    switch (type_) {
    case Type::string:
        data_.string->clear();
        break;
    case Type::array:
        data_.array->clear();
        break;
    case Type::object:
        data_.object->clear();
        break;
    case Type::boolean:
        data_.boolean = false;
        break;
    case Type::real:
        data_.real = 0;
        break;
    default:
        data_.integer = 0;
    }
}

Json::array_t& Json::array_for(int id, const char* text) {
    if (type_ == Type::null)
        *this = array();
    if (type_ != Type::array)
        fail_type(id, text);
    return *data_.array;
}

void Json::push_back(Json value) {
    array_for(308, "cannot use push_back() with ").push_back(std::move(value));
}
void Json::push_back(std::initializer_list<JsonRef> init) {
    if (is_object() && init.size() == 2 && (**init.begin()).is_string()) {
        const std::string key = (**init.begin()).text();
        if (!contains(key))
            (*this)[key] = (init.begin() + 1)->take();
        return;
    }
    push_back(Json(init));
}

std::size_t Json::erase(std::string_view key) {
    if (type_ != Type::object)
        fail_type(307, "cannot use erase() with ");
    if (!lookup(key))
        return 0;
    data_.object->erase(data_.object->begin() + static_cast<std::ptrdiff_t>(position(key)));
    return 1;
}
void Json::erase(std::size_t index) {
    if (type_ != Type::array)
        fail_type(307, "cannot use erase() with ");
    if (index >= data_.array->size())
        throw out_of_range(401, "array index " + std::to_string(index) + " is out of range");
    data_.array->erase(data_.array->begin() + static_cast<std::ptrdiff_t>(index));
}
Json::iterator Json::erase(const_iterator first, const_iterator last) {
    if (first.owner_ != this || last.owner_ != this)
        throw invalid_iterator(203, "iterators do not fit current value");
    const auto from = static_cast<std::ptrdiff_t>(first.place()), to = static_cast<std::ptrdiff_t>(last.place());
    if (type_ == Type::array)
        data_.array->erase(data_.array->begin() + from, data_.array->begin() + to);
    else if (type_ == Type::object)
        data_.object->erase(data_.object->begin() + from, data_.object->begin() + to);
    else
        fail_type(307, "cannot use erase() with ");
    return {this, static_cast<std::size_t>(from)};
}
Json::iterator Json::erase(iterator first, iterator last) {
    return erase(const_iterator(first), const_iterator(last));
}
Json::iterator Json::erase(const_iterator position) {
    if (position.owner_ != this)
        throw invalid_iterator(202, "iterator does not fit current value");
    if (position == cend())
        throw invalid_iterator(205, "iterator out of range");
    return erase(position, position + 1);
}
Json::iterator Json::erase(iterator position) {
    return erase(const_iterator(position));
}

Json::iterator Json::insert(const_iterator position, Json value) {
    if (type_ != Type::array)
        fail_type(309, "cannot use insert() with ");
    if (position.owner_ != this)
        throw invalid_iterator(202, "iterator does not fit current value");
    data_.array->insert(data_.array->begin() + static_cast<std::ptrdiff_t>(position.index_), std::move(value));
    return {this, position.index_};
}
Json::iterator Json::insert(const_iterator position, const_iterator first, const_iterator last) {
    if (type_ != Type::array)
        fail_type(309, "cannot use insert() with ");
    if (position.owner_ != this)
        throw invalid_iterator(202, "iterator does not fit current value");
    if (first.owner_ != last.owner_)
        throw invalid_iterator(210, "iterators do not fit");
    if (first.owner_ == this)
        throw invalid_iterator(211, "passed iterators may not belong to container");
    data_.array->insert(data_.array->begin() + static_cast<std::ptrdiff_t>(position.index_), first, last);
    return {this, position.index_};
}

void Json::update(const Json& other, bool merge) {
    if (type_ == Type::null)
        *this = object();
    if (type_ != Type::object)
        fail_type(312, "cannot use update() with ");
    if (!other.is_object())
        other.fail_type(312, "cannot use update() with ");
    if (&other == this)
        return;
    for (const auto& member : *other.data_.object) {
        Json& mine = (*this)[member->key];
        if (merge && member->value.is_object() && mine.is_object())
            mine.update(member->value, true);
        else
            mine = member->value;
    }
}

// ── Comparison ──────────────────────────────────────────────────────────────

double Json::as_real() const noexcept {
    return type_ == Type::real      ? data_.real
           : type_ == Type::integer ? static_cast<double>(data_.integer)
                                    : static_cast<double>(data_.unsigned_integer);
}

bool Json::equals(const Json& other) const noexcept {
    if (is_number() && other.is_number()) {
        if (type_ == Type::real || other.type_ == Type::real)
            return as_real() == other.as_real();
        return data_.integer == other.data_.integer;
    }
    if (type_ != other.type_)
        return false;
    switch (type_) {
    case Type::null:
        return true;
    case Type::boolean:
        return data_.boolean == other.data_.boolean;
    case Type::string:
        return *data_.string == *other.data_.string;
    case Type::array:
        return *data_.array == *other.data_.array;
    case Type::object:
        return std::equal(data_.object->begin(), data_.object->end(), other.data_.object->begin(), other.data_.object->end(),
                          [](const auto& left, const auto& right) {
                              return left->key == right->key && left->value == right->value;
                          });
    default:
        return false;
    }
}

bool Json::less(const Json& other) const noexcept {
    if (is_number() && other.is_number()) {
        if (type_ == Type::real || other.type_ == Type::real)
            return as_real() < other.as_real();
        if (type_ == Type::unsigned_integer && other.type_ == Type::unsigned_integer)
            return data_.unsigned_integer < other.data_.unsigned_integer;
        return data_.integer < other.data_.integer;
    }
    if (type_ != other.type_) {
        const auto rank = [](Type type) {
            static constexpr int ranks[] = {0, 1, 2, 2, 2, 5, 4, 3, 6};
            return ranks[static_cast<int>(type)];
        };
        return type_ != Type::discarded && other.type_ != Type::discarded && rank(type_) < rank(other.type_);
    }
    switch (type_) {
    case Type::boolean:
        return !data_.boolean && other.data_.boolean;
    case Type::string:
        return *data_.string < *other.data_.string;
    case Type::array:
        return *data_.array < *other.data_.array;
    case Type::object:
        return std::lexicographical_compare(data_.object->begin(), data_.object->end(), other.data_.object->begin(),
                                            other.data_.object->end(), [](const auto& left, const auto& right) {
                                                return left->key != right->key ? left->key < right->key : left->value < right->value;
                                            });
    default:
        return false;
    }
}

// ── Reading ─────────────────────────────────────────────────────────────────

/** Turns yyjson's flat document into values. yyjson limits the depth. */
struct JsonBuilder {
    static void build(yyjson_val* from, Json& to) {
        switch (yyjson_get_type(from)) {
        case YYJSON_TYPE_BOOL:
            to = Json(yyjson_get_bool(from));
            break;
        case YYJSON_TYPE_NUM:
            if (yyjson_is_uint(from))
                to = Json(yyjson_get_uint(from));
            else if (yyjson_is_sint(from))
                to = Json(yyjson_get_sint(from));
            else
                to = Json(yyjson_get_real(from));
            break;
        case YYJSON_TYPE_STR:
            to = Json(std::string(yyjson_get_str(from), yyjson_get_len(from)));
            break;
        case YYJSON_TYPE_ARR: {
            to = Json::array();
            auto& items = *to.data_.array;
            items.resize(yyjson_arr_size(from));
            std::size_t index, count;
            yyjson_val* item;
            yyjson_arr_foreach(from, index, count, item) build(item, items[index]);
            break;
        }
        case YYJSON_TYPE_OBJ: {
            to = Json::object();
            auto& members = *to.data_.object;
            members.reserve(yyjson_obj_size(from));
            std::size_t index, count;
            yyjson_val *key, *value;
            yyjson_obj_foreach(from, index, count, key, value) {
                members.push_back(
                    std::unique_ptr<Json::Member>(new Json::Member{std::string(yyjson_get_str(key), yyjson_get_len(key)), Json()}));
                build(value, members.back()->value);
            }
            sort(members);
            break;
        }
        default:
            to = Json();
        }
    }
    // Sorted by key; of equal keys the last one in the text stays.
    static void sort(Json::object_t& members) {
        if (std::adjacent_find(members.begin(), members.end(), [](const auto& left, const auto& right) {
                return !(left->key < right->key);
            }) == members.end())
            return;
        std::stable_sort(members.begin(), members.end(), sorted_before);
        auto kept = std::unique(members.rbegin(), members.rend(), [](const auto& left, const auto& right) {
            return left->key == right->key;
        });
        members.erase(members.begin(), kept.base());
    }
    static Json discarded() {
        Json result;
        result.type_ = Json::Type::discarded;
        return result;
    }
    using Document = std::unique_ptr<yyjson_doc, void (*)(yyjson_doc*)>;
    static Document document(char* text, std::size_t& size, yyjson_read_flag flags, yyjson_read_err& error) {
        // Zeros after the text, as a crash can leave in a file, end it.
        while (size && text[size - 1] == '\0')
            --size;
        return Document(yyjson_read_opts(text, size, flags | YYJSON_READ_ALLOW_BOM, nullptr, &error), yyjson_doc_free);
    }
    static Json read(char* text, std::size_t size, yyjson_read_flag flags, bool exceptions) {
        yyjson_read_err error;
        const auto document = JsonBuilder::document(text, size, flags, error);
        if (document) {
            Json result;
            build(yyjson_doc_get_root(document.get()), result);
            return result;
        }
        if (!exceptions)
            return discarded();
        std::size_t line = 1, column = 1;
        for (std::size_t index = 0; index < std::min(error.pos, size); ++index, ++column)
            if (text[index] == '\n') {
                ++line;
                column = 0;
            }
        throw Json::parse_error(101, "parse error at line " + std::to_string(line) + ", column " + std::to_string(column) + ": " +
                                         error.msg);
    }
};

Json Json::parse(std::string_view text, std::nullptr_t, bool exceptions) {
    // Without the in-place flag yyjson only reads the text.
    return JsonBuilder::read(const_cast<char*>(text.data()), text.size(), YYJSON_READ_NOFLAG, exceptions);
}

bool Json::valid(std::string&& text) {
    std::size_t size = text.size();
    text.append(YYJSON_PADDING_SIZE, '\0');
    yyjson_read_err error;
    return JsonBuilder::document(text.data(), size, YYJSON_READ_INSITU, error) != nullptr;
}

Json Json::parse(std::istream& input, std::nullptr_t, bool exceptions) {
    std::string text;
    char block[16 * 1024];
    while (input.read(block, sizeof block) || input.gcount() > 0)
        text.append(block, static_cast<std::size_t>(input.gcount()));
    // Reaching the end is not a failure: callers check the stream afterwards.
    input.clear(input.rdstate() & (std::ios::eofbit | std::ios::badbit));
    // Read in place: a long chat is then not copied once more.
    const std::size_t size = text.size();
    text.append(YYJSON_PADDING_SIZE, '\0');
    return JsonBuilder::read(text.data(), size, YYJSON_READ_INSITU, exceptions);
}

// ── Writing ─────────────────────────────────────────────────────────────────

/** Writes to a string, or in blocks to a stream. */
class JsonWriter {
public:
    JsonWriter(std::string& buffer, std::ostream* output, int indent, char fill, bool ascii, Json::error_handler_t on_invalid)
        : buffer_(buffer)
        , output_(output)
        , indent_(indent)
        , fill_(fill)
        , ascii_(ascii)
        , on_invalid_(on_invalid) {}

    void write(const Json& value, std::size_t depth = 0) {
        switch (value.type_) {
        case Json::Type::null:
            buffer_ += "null";
            break;
        case Json::Type::boolean:
            buffer_ += value.data_.boolean ? "true" : "false";
            break;
        case Json::Type::integer:
            buffer_ += std::to_string(value.data_.integer);
            break;
        case Json::Type::unsigned_integer:
            buffer_ += std::to_string(value.data_.unsigned_integer);
            break;
        case Json::Type::real:
            real(value.data_.real);
            break;
        case Json::Type::string:
            string(*value.data_.string);
            break;
        case Json::Type::array:
            list('[', ']', *value.data_.array, depth, [&](const Json& item) {
                write(item, depth + 1);
            });
            break;
        case Json::Type::object:
            list('{', '}', *value.data_.object, depth, [&](const std::unique_ptr<Json::Member>& member) {
                string(member->key);
                buffer_ += indent_ < 0 ? ":" : ": ";
                write(member->value, depth + 1);
            });
            break;
        case Json::Type::discarded:
            buffer_ += "<discarded>";
        }
    }
    void flush() {
        if (output_) {
            output_->write(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
            buffer_.clear();
        }
    }

private:
    static constexpr std::size_t kBlock = 16 * 1024;

    template <class Items, class Write>
    void list(char open, char close, const Items& items, std::size_t depth, const Write& item) {
        buffer_ += open;
        bool first = true;
        for (const auto& element : items) {
            if (!first)
                buffer_ += ',';
            first = false;
            line(depth + 1);
            item(element);
            if (output_ && buffer_.size() >= kBlock)
                flush();
        }
        if (!first)
            line(depth);
        buffer_ += close;
    }
    void line(std::size_t depth) {
        if (indent_ < 0)
            return;
        buffer_ += '\n';
        buffer_.append(depth * static_cast<std::size_t>(indent_), fill_);
    }

    // yyjson finds the shortest digits; they are laid out as the agent always
    // wrote them (1.0, 0.0001, 1e+20), so saved files do not change.
    void real(double number) {
        if (!std::isfinite(number)) {
            buffer_ += "null";
            return;
        }
        if (std::signbit(number))
            buffer_ += '-';
        number = std::fabs(number);
        if (number == 0) {
            buffer_ += "0.0";
            return;
        }
        char text[64];
        yyjson_val value{};
        yyjson_set_real(&value, number);
        const char* end = yyjson_write_number(&value, text);
        std::string digits;
        int point = 0, exponent = 0;
        bool fraction = false;
        for (const char* at = text; at < end; ++at) {
            if (*at == '.')
                fraction = true;
            else if (*at == 'e' || *at == 'E') {
                exponent = std::atoi(at + 1);
                break;
            } else {
                digits += *at;
                point += !fraction;
            }
        }
        const std::size_t lead = digits.find_first_not_of('0');
        digits.erase(0, lead);
        digits.erase(digits.find_last_not_of('0') + 1);
        // The value is 0.digits * 10^point.
        point += exponent - static_cast<int>(lead);
        const int count = static_cast<int>(digits.size());
        if (count <= point && point <= std::numeric_limits<double>::digits10) {
            buffer_ += digits;
            buffer_.append(static_cast<std::size_t>(point - count), '0');
            buffer_ += ".0";
        } else if (0 < point && point <= std::numeric_limits<double>::digits10) {
            buffer_ += digits.insert(static_cast<std::size_t>(point), 1, '.');
        } else if (-4 < point && point <= 0) {
            buffer_ += "0.";
            buffer_.append(static_cast<std::size_t>(-point), '0');
            buffer_ += digits;
        } else {
            buffer_ += digits[0];
            if (count > 1)
                buffer_.append(1, '.').append(digits, 1, std::string::npos);
            const int power = point - 1;
            buffer_ += power < 0 ? "e-" : "e+";
            if (std::abs(power) < 10)
                buffer_ += '0';
            buffer_ += std::to_string(std::abs(power));
        }
    }

    void escape(unsigned unit) {
        static constexpr char hex[] = "0123456789abcdef";
        buffer_ += "\\u";
        for (int shift = 12; shift >= 0; shift -= 4)
            buffer_ += hex[(unit >> shift) & 15];
    }
    void special(unsigned char byte) {
        switch (byte) {
        case '"':
            buffer_ += "\\\"";
            break;
        case '\\':
            buffer_ += "\\\\";
            break;
        case '\b':
            buffer_ += "\\b";
            break;
        case '\t':
            buffer_ += "\\t";
            break;
        case '\n':
            buffer_ += "\\n";
            break;
        case '\f':
            buffer_ += "\\f";
            break;
        case '\r':
            buffer_ += "\\r";
            break;
        default:
            escape(byte);
        }
    }
    void string(const std::string& text) {
        buffer_ += '"';
        std::size_t plain = 0, index = 0;
        const auto copy = [&] {
            buffer_.append(text, plain, index - plain);
        };
        while (index < text.size()) {
            const auto byte = static_cast<unsigned char>(text[index]);
            if (byte < 0x80) {
                if (byte < 0x20 || byte == '"' || byte == '\\' || (ascii_ && byte == 0x7F)) {
                    copy();
                    special(byte);
                    plain = ++index;
                } else {
                    ++index;
                }
                continue;
            }
            unsigned point = 0;
            const std::size_t length = sequence(text, index, point);
            if (point) {
                if (ascii_) {
                    copy();
                    if (point > 0xFFFF) {
                        escape(0xD7C0 + (point >> 10));
                        escape(0xDC00 + (point & 0x3FF));
                    } else {
                        escape(point);
                    }
                    plain = index + length;
                }
                index += length;
                continue;
            }
            if (on_invalid_ == Json::error_handler_t::strict)
                invalid(text, index, length);
            copy();
            if (ascii_)
                escape(0xFFFD);
            else
                buffer_ += "\xEF\xBF\xBD";
            index += length;
            plain = index;
        }
        copy();
        buffer_ += '"';
    }
    // The length of the character at `start` and its code point; when it is not
    // valid UTF-8, 0 and the length of the part that one U+FFFD replaces.
    static std::size_t sequence(const std::string& text, std::size_t start, unsigned& point) {
        const auto lead = static_cast<unsigned char>(text[start]);
        const std::size_t length = lead >= 0xC2 && lead <= 0xDF ? 2 : (lead & 0xF0) == 0xE0 ? 3 : lead >= 0xF0 && lead <= 0xF4 ? 4 : 0;
        point = 0;
        if (!length)
            return 1;
        unsigned value = lead & (0xFFU >> (length + 1));
        for (std::size_t offset = 1; offset < length; ++offset) {
            if (start + offset >= text.size())
                return offset;
            const auto byte = static_cast<unsigned char>(text[start + offset]);
            unsigned char low = 0x80, high = 0xBF;
            if (offset == 1) {
                low = lead == 0xE0 ? 0xA0 : lead == 0xF0 ? 0x90 : 0x80;
                high = lead == 0xED ? 0x9F : lead == 0xF4 ? 0x8F : 0xBF;
            }
            if (byte < low || byte > high)
                return offset;
            value = (value << 6) | (byte & 0x3F);
        }
        point = value;
        return length;
    }
    [[noreturn]] static void invalid(const std::string& text, std::size_t start, std::size_t length) {
        static constexpr char hex[] = "0123456789ABCDEF";
        // The byte that broke the sequence, or the last one when it only ended early.
        const bool single = !starts_sequence(text[start]);
        const std::size_t index = single ? start : start + length;
        const bool ended = index >= text.size();
        const auto byte = static_cast<unsigned char>(ended ? text.back() : text[index]);
        const std::string shown{hex[byte >> 4], hex[byte & 15]};
        throw Json::type_error(316, ended ? "incomplete UTF-8 string; last byte: 0x" + shown
                                          : "invalid UTF-8 byte at index " + std::to_string(index) + ": 0x" + shown);
    }
    static bool starts_sequence(char lead) {
        const auto byte = static_cast<unsigned char>(lead);
        return byte >= 0xC2 && byte <= 0xF4;
    }

    std::string& buffer_;
    std::ostream* output_;
    int indent_;
    char fill_;
    bool ascii_;
    Json::error_handler_t on_invalid_;
};

std::string Json::dump(int indent, char fill, bool ensure_ascii, error_handler_t on_invalid_utf8) const {
    std::string result;
    JsonWriter(result, nullptr, indent, fill, ensure_ascii, on_invalid_utf8).write(*this);
    return result;
}

void Json::write(std::ostream& output, int indent, error_handler_t on_invalid_utf8) const {
    std::string buffer;
    JsonWriter writer(buffer, &output, indent, ' ', false, on_invalid_utf8);
    writer.write(*this);
    writer.flush();
}

std::ostream& operator<<(std::ostream& output, const Json& value) {
    const auto width = output.width(0);
    value.write(output, width > 0 ? static_cast<int>(width) : -1, Json::error_handler_t::strict);
    return output;
}

} // namespace nebula
