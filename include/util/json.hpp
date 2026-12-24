#pragma once
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <iosfwd>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// A JSON value. yyjson reads the text and formats the numbers; this type holds
// the result as ordinary C++ values. Object keys are always sorted, so equal
// values give equal bytes: provider prompt caching and chat revisions rely on it.
namespace nebula {

class Json;
class JsonRef;
template <bool Const>
class JsonItem;

namespace json_detail {
template <class T, class = void>
struct is_range : std::false_type {};
template <class T>
struct is_range<
    T, std::void_t<typename T::value_type, decltype(std::declval<const T&>().begin()), decltype(std::declval<const T&>().end())>>
    : std::true_type {};
template <class T, class = void>
struct is_map : std::false_type {};
template <class T>
struct is_map<T, std::void_t<typename T::mapped_type, typename T::key_type>>
    : std::is_constructible<std::string, typename T::key_type> {};
template <class T>
struct is_vector : std::false_type {};
template <class T, class A>
struct is_vector<std::vector<T, A>> : std::true_type {};
template <class T>
struct is_pair : std::false_type {};
template <class A, class B>
struct is_pair<std::pair<A, B>> : std::true_type {};
template <class T>
using bare = std::remove_cv_t<std::remove_reference_t<T>>;
template <class T>
inline constexpr bool is_text =
    std::is_constructible_v<std::string, const T&> && !std::is_arithmetic_v<T> && !std::is_same_v<T, std::nullptr_t>;
// What a value can be made from, besides another Json and a brace list.
template <class T>
inline constexpr bool is_source =
    !std::is_same_v<T, Json> && !std::is_same_v<T, JsonRef> && !std::is_base_of_v<std::exception, T> &&
    (std::is_same_v<T, std::nullptr_t> || std::is_arithmetic_v<T> || std::is_enum_v<T> || is_text<T> || is_map<T>::value ||
     is_range<T>::value || is_pair<T>::value || std::is_same_v<T, std::vector<bool>::reference>);
// What a value converts to by itself.
template <class T>
inline constexpr bool is_target =
    !std::is_pointer_v<T> && !std::is_same_v<T, std::nullptr_t> && !std::is_same_v<T, char> &&
    (std::is_same_v<T, std::string> || std::is_arithmetic_v<T> || std::is_enum_v<T> || is_map<T>::value ||
     (is_range<T>::value && !std::is_same_v<T, std::string_view> && !is_text<T> && !std::is_same_v<T, std::initializer_list<char>>));
} // namespace json_detail

class Json {
public:
    enum class Type : std::uint8_t { null, boolean, integer, unsigned_integer, real, string, array, object, discarded };
    enum class error_handler_t { strict, replace };

    class exception : public std::exception {
    public:
        const char* what() const noexcept override {
            return text_.c_str();
        }
        const int id;

    protected:
        exception(const char* kind, int id, const std::string& text);

    private:
        std::string text_;
    };
    struct parse_error : exception {
        parse_error(int id, const std::string& text)
            : exception("parse_error", id, text) {}
    };
    struct type_error : exception {
        type_error(int id, const std::string& text)
            : exception("type_error", id, text) {}
    };
    struct out_of_range : exception {
        out_of_range(int id, const std::string& text)
            : exception("out_of_range", id, text) {}
    };
    struct invalid_iterator : exception {
        invalid_iterator(int id, const std::string& text)
            : exception("invalid_iterator", id, text) {}
    };

    using value_type = Json;
    using reference = Json&;
    using const_reference = const Json&;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using array_t = std::vector<Json>;
    struct Member;
    // Sorted by key. Members keep their address when others come and go.
    using object_t = std::vector<std::unique_ptr<Member>>;

    template <bool Const>
    class Iterator;
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;
    template <bool Const>
    class Items;

    Json() noexcept {}
    Json(std::nullptr_t) noexcept {}
    Json(const Json& other);
    Json(Json&& other) noexcept
        : data_(other.data_)
        , type_(other.type_) {
        other.type_ = Type::null;
    }
    // An object when every element is a [string, value] pair, otherwise an array.
    Json(std::initializer_list<JsonRef> init);
    template <class T, class U = json_detail::bare<T>, std::enable_if_t<json_detail::is_source<U>, int> = 0>
    Json(T&& value) {
        assign(std::forward<T>(value));
    }
    ~Json() {
        if (type_ >= Type::string && type_ <= Type::object)
            destroy();
    }
    Json& operator=(Json other) noexcept {
        swap(other);
        return *this;
    }
    void swap(Json& other) noexcept {
        std::swap(data_, other.data_);
        std::swap(type_, other.type_);
    }
    friend void swap(Json& left, Json& right) noexcept {
        left.swap(right);
    }

    static Json array();
    static Json array(std::initializer_list<JsonRef> init);
    static Json object();
    static Json object(std::initializer_list<JsonRef> init);

    // The middle argument is always null: there is no parser callback. Without
    // exceptions, invalid text gives a value for which is_discarded() is true.
    static Json parse(std::string_view text, std::nullptr_t = nullptr, bool exceptions = true);
    /** Whether parse() would accept the text; much cheaper, as no value is built. Changes `text`. */
    static bool valid(std::string&& text);
    static Json parse(const std::string& text, std::nullptr_t = nullptr, bool exceptions = true) {
        return parse(std::string_view(text), nullptr, exceptions);
    }
    static Json parse(const char* text, std::nullptr_t = nullptr, bool exceptions = true) {
        return parse(std::string_view(text), nullptr, exceptions);
    }
    static Json parse(std::istream& input, std::nullptr_t = nullptr, bool exceptions = true);
    static Json parse(std::istream&& input, std::nullptr_t = nullptr, bool exceptions = true) {
        return parse(input, nullptr, exceptions);
    }
    template <class It, class = typename std::iterator_traits<It>::value_type>
    static Json parse(It first, It last, std::nullptr_t = nullptr, bool exceptions = true) {
        const std::string text(first, last);
        return parse(std::string_view(text), nullptr, exceptions);
    }

    std::string dump(int indent = -1, char fill = ' ', bool ensure_ascii = false,
                     error_handler_t on_invalid_utf8 = error_handler_t::strict) const;
    void write(std::ostream& output, int indent, error_handler_t on_invalid_utf8) const;
    friend std::ostream& operator<<(std::ostream& output, const Json& value);

    Type type() const noexcept {
        return type_;
    }
    const char* type_name() const noexcept;
    bool is_null() const noexcept {
        return type_ == Type::null;
    }
    bool is_boolean() const noexcept {
        return type_ == Type::boolean;
    }
    bool is_number() const noexcept {
        return is_number_integer() || type_ == Type::real;
    }
    bool is_number_integer() const noexcept {
        return type_ == Type::integer || type_ == Type::unsigned_integer;
    }
    bool is_number_unsigned() const noexcept {
        return type_ == Type::unsigned_integer;
    }
    bool is_number_float() const noexcept {
        return type_ == Type::real;
    }
    bool is_string() const noexcept {
        return type_ == Type::string;
    }
    bool is_array() const noexcept {
        return type_ == Type::array;
    }
    bool is_object() const noexcept {
        return type_ == Type::object;
    }
    bool is_structured() const noexcept {
        return is_array() || is_object();
    }
    bool is_primitive() const noexcept {
        return type_ <= Type::string;
    }
    bool is_discarded() const noexcept {
        return type_ == Type::discarded;
    }

    template <class T>
    T get() const {
        static_assert(std::is_same_v<T, json_detail::bare<T>>, "get by value; use get_ref for references");
        if constexpr (std::is_same_v<T, Json>)
            return *this;
        else if constexpr (std::is_same_v<T, std::string>)
            return text();
        else if constexpr (std::is_same_v<T, bool>)
            return truth();
        else if constexpr (std::is_enum_v<T>)
            return static_cast<T>(number<std::underlying_type_t<T>>());
        else if constexpr (std::is_arithmetic_v<T>)
            return number<T>();
        else if constexpr (json_detail::is_map<T>::value)
            return members<T>();
        else
            return elements<T>();
    }
    template <class T>
    T& get_to(T& target) const {
        target = get<T>();
        return target;
    }
    template <class T, std::enable_if_t<json_detail::is_target<T>, int> = 0>
    operator T() const {
        return get<T>();
    }
    template <class Ref>
    Ref get_ref() {
        return ref<Ref>(*this);
    }
    template <class Ref>
    Ref get_ref() const {
        static_assert(std::is_const_v<std::remove_reference_t<Ref>>);
        return ref<Ref>(*this);
    }

    Json& at(std::string_view key);
    const Json& at(std::string_view key) const;
    Json& at(std::size_t index);
    const Json& at(std::size_t index) const;
    template <class T, std::enable_if_t<std::is_integral_v<T>, int> = 0>
    Json& at(T index) {
        return at(static_cast<std::size_t>(index));
    }
    template <class T, std::enable_if_t<std::is_integral_v<T>, int> = 0>
    const Json& at(T index) const {
        return at(static_cast<std::size_t>(index));
    }
    // Adds a missing key as null; on a const value a missing key throws.
    Json& operator[](std::string_view key);
    const Json& operator[](std::string_view key) const {
        return subscript(key);
    }
    Json& operator[](const std::string& key) {
        return (*this)[std::string_view(key)];
    }
    const Json& operator[](const std::string& key) const {
        return subscript(key);
    }
    // Templates, so that [0] is an index and never a null key.
    template <class T>
    Json& operator[](T* key) {
        return (*this)[std::string_view(key)];
    }
    template <class T>
    const Json& operator[](T* key) const {
        return subscript(key);
    }
    Json& operator[](std::size_t index);
    const Json& operator[](std::size_t index) const;

    // The member, or the default when it is missing. A member of another type throws.
    template <class T>
    auto value(std::string_view key, T&& fallback) const {
        using Plain = std::decay_t<T>;
        using Result = std::conditional_t<std::is_same_v<Plain, const char*> || std::is_same_v<Plain, char*>, std::string, Plain>;
        if (type_ != Type::object)
            fail_type(306, "cannot use value() with ");
        if (const Json* found = lookup(key))
            return found->get<Result>();
        return Result(std::forward<T>(fallback));
    }
    Json value(std::string_view key, std::initializer_list<JsonRef> fallback) const;

    bool contains(std::string_view key) const noexcept {
        return lookup(key) != nullptr;
    }
    std::size_t count(std::string_view key) const noexcept {
        return contains(key) ? 1 : 0;
    }
    iterator find(std::string_view key);
    const_iterator find(std::string_view key) const;

    iterator begin() noexcept;
    iterator end() noexcept;
    const_iterator begin() const noexcept;
    const_iterator end() const noexcept;
    const_iterator cbegin() const noexcept;
    const_iterator cend() const noexcept;
    reverse_iterator rbegin() noexcept;
    reverse_iterator rend() noexcept;
    const_reverse_iterator rbegin() const noexcept;
    const_reverse_iterator rend() const noexcept;
    // Pairs of key and value; an array's keys are its indexes.
    Items<false> items() noexcept;
    Items<true> items() const noexcept;

    Json& front();
    const Json& front() const {
        return const_cast<Json*>(this)->front();
    }
    Json& back();
    const Json& back() const {
        return const_cast<Json*>(this)->back();
    }
    bool empty() const noexcept {
        return size() == 0;
    }
    std::size_t size() const noexcept;
    void clear() noexcept;

    void push_back(Json value);
    // A [string, value] pair pushed to an object adds that member.
    void push_back(std::initializer_list<JsonRef> init);
    template <class... Args>
    Json& emplace_back(Args&&... args) {
        return array_for(311, "cannot use emplace_back() with ").emplace_back(std::forward<Args>(args)...);
    }
    template <class T>
    std::pair<iterator, bool> emplace(std::string_view key, T&& value);
    Json& operator+=(Json value) {
        push_back(std::move(value));
        return *this;
    }
    std::size_t erase(std::string_view key);
    void erase(std::size_t index);
    template <class T, std::enable_if_t<std::is_integral_v<T>, int> = 0>
    void erase(T index) {
        erase(static_cast<std::size_t>(index));
    }
    iterator erase(iterator position);
    iterator erase(const_iterator position);
    iterator erase(iterator first, iterator last);
    iterator erase(const_iterator first, const_iterator last);
    iterator insert(const_iterator position, Json value);
    iterator insert(const_iterator position, const_iterator first, const_iterator last);
    // Takes over other's members; with merge, objects under the same key are joined.
    void update(const Json& other, bool merge = false);

    friend bool operator==(const Json& left, const Json& right) noexcept {
        return left.equals(right);
    }
    friend bool operator!=(const Json& left, const Json& right) noexcept {
        return !left.equals(right);
    }
    friend bool operator<(const Json& left, const Json& right) noexcept {
        return left.less(right);
    }
    friend bool operator>(const Json& left, const Json& right) noexcept {
        return right.less(left);
    }
    template <class T, std::enable_if_t<std::is_scalar_v<T>, int> = 0>
    friend bool operator==(const Json& left, T right) {
        return left.equals(Json(right));
    }
    template <class T, std::enable_if_t<std::is_scalar_v<T>, int> = 0>
    friend bool operator==(T left, const Json& right) {
        return right.equals(Json(left));
    }
    template <class T, std::enable_if_t<std::is_scalar_v<T>, int> = 0>
    friend bool operator!=(const Json& left, T right) {
        return !left.equals(Json(right));
    }
    template <class T, std::enable_if_t<std::is_scalar_v<T>, int> = 0>
    friend bool operator!=(T left, const Json& right) {
        return !right.equals(Json(left));
    }

private:
    friend struct JsonBuilder;
    friend class JsonWriter;
    union Data {
        std::int64_t integer = 0;
        std::uint64_t unsigned_integer;
        double real;
        bool boolean;
        std::string* string;
        array_t* array;
        object_t* object;
    };
    Data data_;
    Type type_ = Type::null;

    template <class T>
    void assign(T&& value) {
        using U = json_detail::bare<T>;
        if constexpr (std::is_same_v<U, std::nullptr_t>) {
        } else if constexpr (std::is_same_v<U, bool> || std::is_same_v<U, std::vector<bool>::reference>) {
            data_.boolean = value;
            type_ = Type::boolean;
        } else if constexpr (std::is_enum_v<U>) {
            assign(static_cast<std::underlying_type_t<U>>(value));
        } else if constexpr (std::is_floating_point_v<U>) {
            data_.real = static_cast<double>(value);
            type_ = Type::real;
        } else if constexpr (std::is_integral_v<U> && std::is_unsigned_v<U>) {
            data_.unsigned_integer = value;
            type_ = Type::unsigned_integer;
        } else if constexpr (std::is_integral_v<U>) {
            data_.integer = value;
            type_ = Type::integer;
        } else if constexpr (std::is_same_v<U, array_t>) {
            data_.array = new array_t(std::forward<T>(value));
            type_ = Type::array;
        } else if constexpr (json_detail::is_text<U>) {
            data_.string = new std::string(std::forward<T>(value));
            type_ = Type::string;
        } else if constexpr (json_detail::is_map<U>::value) {
            *this = object();
            for (const auto& [key, item] : value)
                (*this)[std::string_view(key)] = Json(item);
        } else if constexpr (json_detail::is_pair<U>::value) {
            *this = array();
            data_.array->emplace_back(value.first);
            data_.array->emplace_back(value.second);
        } else {
            *this = array();
            for (const auto& item : value)
                data_.array->emplace_back(item);
        }
    }

    const std::string& text() const;
    bool truth() const;
    template <class T>
    T number() const {
        switch (type_) {
        case Type::integer:
            return static_cast<T>(data_.integer);
        case Type::unsigned_integer:
            return static_cast<T>(data_.unsigned_integer);
        case Type::real:
            return static_cast<T>(data_.real);
        case Type::boolean:
            // As before: the widest types refuse a boolean, the others take it.
            if constexpr (!std::is_same_v<T, std::int64_t> && !std::is_same_v<T, std::uint64_t> && !std::is_same_v<T, double>)
                return static_cast<T>(data_.boolean);
            [[fallthrough]];
        default:
            fail_type(302, "type must be number, but is ");
        }
    }
    template <class T>
    T elements() const {
        if (type_ != Type::array)
            fail_type(302, "type must be array, but is ");
        T result;
        if constexpr (json_detail::is_vector<T>::value)
            result.reserve(data_.array->size());
        for (const Json& item : *data_.array)
            result.insert(result.end(), item.get<typename T::value_type>());
        return result;
    }
    template <class T>
    T members() const;
    template <class Ref, class Self>
    static Ref ref(Self& self) {
        using U = json_detail::bare<Ref>;
        if constexpr (std::is_same_v<U, std::string>) {
            if (self.type_ == Type::string)
                return *self.data_.string;
        } else if constexpr (std::is_same_v<U, array_t>) {
            if (self.type_ == Type::array)
                return *self.data_.array;
        } else {
            static_assert(std::is_same_v<U, std::string>, "get_ref gives a string or an array");
        }
        self.fail_type(303, "incompatible ReferenceType for get_ref, actual type is ");
    }

    [[noreturn]] void fail_type(int id, const char* text) const;
    void destroy() noexcept;
    double as_real() const noexcept;
    bool equals(const Json& other) const noexcept;
    bool less(const Json& other) const noexcept;
    const Json* lookup(std::string_view key) const noexcept;
    const Json& subscript(std::string_view key) const;
    std::size_t position(std::string_view key) const noexcept;
    array_t& array_for(int id, const char* text);
};

struct Json::Member {
    const std::string key;
    Json value;
};

/** An element of a brace list: it moves temporaries in and copies the rest. */
class JsonRef {
public:
    JsonRef(Json&& value)
        : owned_(std::move(value)) {}
    JsonRef(const Json& value)
        : reference_(&value) {}
    JsonRef(std::initializer_list<JsonRef> init)
        : owned_(init) {}
    template <class T, std::enable_if_t<json_detail::is_source<json_detail::bare<T>>, int> = 0>
    JsonRef(T&& value)
        : owned_(std::forward<T>(value)) {}
    Json take() const {
        return reference_ ? *reference_ : std::move(owned_);
    }
    const Json& operator*() const {
        return reference_ ? *reference_ : owned_;
    }

private:
    mutable Json owned_;
    const Json* reference_ = nullptr;
};

/**
 * Over an array's elements or an object's members; any other value counts as
 * its own single element, and null as none. An object's iterator stays valid
 * when other members are added or removed.
 */
template <bool Const>
class Json::Iterator {
    using Owner = std::conditional_t<Const, const Json, Json>;

public:
    using iterator_category = std::random_access_iterator_tag;
    using value_type = Json;
    using difference_type = std::ptrdiff_t;
    using reference = Owner&;
    using pointer = Owner*;

    Iterator() = default;
    template <bool Other, std::enable_if_t<Const && !Other, int> = 0>
    Iterator(const Iterator<Other>& other)
        : owner_(other.owner_)
        , member_(other.member_)
        , index_(other.index_) {}

    reference operator*() const {
        if (member_)
            return member_->value;
        return owner_->type_ == Type::array ? (*owner_->data_.array)[index_] : *owner_;
    }
    pointer operator->() const {
        return &**this;
    }
    reference operator[](difference_type offset) const {
        return *(*this + offset);
    }
    const std::string& key() const {
        if (!member_)
            throw invalid_iterator(207, "cannot use key() for non-object iterators");
        return member_->key;
    }
    reference value() const {
        return **this;
    }
    Iterator& operator++() {
        return *this += 1;
    }
    Iterator operator++(int) {
        Iterator before = *this;
        ++*this;
        return before;
    }
    Iterator& operator--() {
        return *this += -1;
    }
    Iterator operator--(int) {
        Iterator before = *this;
        --*this;
        return before;
    }
    Iterator& operator+=(difference_type offset) {
        if (owner_->type_ == Type::object)
            index_ = place();
        index_ += static_cast<std::size_t>(offset);
        settle();
        return *this;
    }
    Iterator& operator-=(difference_type offset) {
        return *this += -offset;
    }
    friend Iterator operator+(Iterator it, difference_type offset) {
        return it += offset;
    }
    friend Iterator operator+(difference_type offset, Iterator it) {
        return it += offset;
    }
    friend Iterator operator-(Iterator it, difference_type offset) {
        return it -= offset;
    }
    friend difference_type operator-(const Iterator& left, const Iterator& right) {
        return static_cast<difference_type>(left.place()) - static_cast<difference_type>(right.place());
    }
    template <bool Other>
    bool operator==(const Iterator<Other>& other) const {
        if (owner_ && owner_->type_ == Type::object)
            return member_ == other.member_;
        return index_ == other.index_;
    }
    template <bool Other>
    bool operator!=(const Iterator<Other>& other) const {
        return !(*this == other);
    }
    friend bool operator<(const Iterator& left, const Iterator& right) {
        return left.place() < right.place();
    }
    friend bool operator>(const Iterator& left, const Iterator& right) {
        return right < left;
    }
    friend bool operator<=(const Iterator& left, const Iterator& right) {
        return !(right < left);
    }
    friend bool operator>=(const Iterator& left, const Iterator& right) {
        return !(left < right);
    }

private:
    friend class Json;
    template <bool>
    friend class Iterator;
    Iterator(Owner* owner, std::size_t index)
        : owner_(owner)
        , index_(index) {
        settle();
    }
    // The index now: members may have been added or removed before this one.
    std::size_t place() const {
        if (!owner_ || owner_->type_ != Type::object)
            return index_;
        const auto& members = *owner_->data_.object;
        if (!member_)
            return members.size();
        return index_ < members.size() && members[index_].get() == member_ ? index_ : owner_->position(member_->key);
    }
    void settle() {
        member_ =
            owner_->type_ == Type::object && index_ < owner_->data_.object->size() ? (*owner_->data_.object)[index_].get() : nullptr;
    }

    Owner* owner_ = nullptr;
    std::conditional_t<Const, const Member, Member>* member_ = nullptr;
    std::size_t index_ = 0;
};

/** What items() gives: a key and its value. */
template <bool Const>
class JsonItem {
    using Inner = Json::Iterator<Const>;

public:
    const std::string& key() const {
        return array_ ? index_text_ : inner_.key();
    }
    typename Inner::reference value() const {
        return *inner_;
    }
    template <std::size_t N>
    decltype(auto) get() const {
        if constexpr (N == 0)
            return key();
        else
            return value();
    }

private:
    friend class Json::Items<Const>;
    Inner inner_;
    std::size_t index_ = 0;
    bool array_ = false;
    std::string index_text_;
};

template <bool Const>
class Json::Items {
    using Owner = std::conditional_t<Const, const Json, Json>;

public:
    class iterator {
    public:
        using iterator_category = std::input_iterator_tag;
        using value_type = JsonItem<Const>;
        using difference_type = std::ptrdiff_t;
        using reference = const value_type&;
        using pointer = const value_type*;
        reference operator*() const {
            return item_;
        }
        pointer operator->() const {
            return &item_;
        }
        iterator& operator++() {
            ++item_.inner_;
            ++item_.index_;
            name();
            return *this;
        }
        bool operator==(const iterator& other) const {
            return item_.inner_ == other.item_.inner_;
        }
        bool operator!=(const iterator& other) const {
            return !(*this == other);
        }

    private:
        friend class Items;
        iterator(Json::Iterator<Const> inner, bool array) {
            item_.inner_ = inner;
            item_.array_ = array;
            name();
        }
        void name() {
            if (item_.array_)
                item_.index_text_ = std::to_string(item_.index_);
        }
        value_type item_;
    };
    iterator begin() const {
        return {owner_->begin(), !owner_->is_object()};
    }
    iterator end() const {
        return {owner_->end(), false};
    }

private:
    friend class Json;
    explicit Items(Owner* owner)
        : owner_(owner) {}
    Owner* owner_;
};

inline Json::iterator Json::begin() noexcept {
    return {this, 0};
}
inline Json::iterator Json::end() noexcept {
    return {this, size()};
}
inline Json::const_iterator Json::begin() const noexcept {
    return {this, 0};
}
inline Json::const_iterator Json::end() const noexcept {
    return {this, size()};
}
inline Json::const_iterator Json::cbegin() const noexcept {
    return begin();
}
inline Json::const_iterator Json::cend() const noexcept {
    return end();
}
inline Json::reverse_iterator Json::rbegin() noexcept {
    return reverse_iterator(end());
}
inline Json::reverse_iterator Json::rend() noexcept {
    return reverse_iterator(begin());
}
inline Json::const_reverse_iterator Json::rbegin() const noexcept {
    return const_reverse_iterator(end());
}
inline Json::const_reverse_iterator Json::rend() const noexcept {
    return const_reverse_iterator(begin());
}
inline Json::Items<false> Json::items() noexcept {
    return Items<false>(this);
}
inline Json::Items<true> Json::items() const noexcept {
    return Items<true>(this);
}

template <class T>
std::pair<Json::iterator, bool> Json::emplace(std::string_view key, T&& value) {
    if (contains(key))
        return {find(key), false};
    (*this)[key] = Json(std::forward<T>(value));
    return {find(key), true};
}
template <class T>
T Json::members() const {
    if (type_ != Type::object)
        fail_type(302, "type must be object, but is ");
    T result;
    for (const auto& member : *data_.object)
        result.emplace(member->key, member->value.get<typename T::mapped_type>());
    return result;
}

} // namespace nebula

// Structured bindings: for (const auto& [key, value] : object.items()).
namespace std {
template <bool Const>
struct tuple_size<nebula::JsonItem<Const>> : integral_constant<size_t, 2> {};
template <bool Const>
struct tuple_element<0, nebula::JsonItem<Const>> {
    using type = const string&;
};
template <bool Const>
struct tuple_element<1, nebula::JsonItem<Const>> {
    using type = typename nebula::Json::Iterator<Const>::reference;
};
} // namespace std
