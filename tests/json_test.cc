#include "util/json.hpp"
#include <algorithm>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

using json = nebula::Json;

namespace {
void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}
void same(const std::string& actual, const std::string& expected) {
    require(actual == expected, "expected " + expected + ", got " + actual);
}
template <class Call>
std::string error(const Call& call) {
    try {
        call();
    } catch (const json::exception& failure) {
        return failure.what();
    }
    return "no error";
}

void writes_the_same_bytes() {
    same(json({{"b", 1}, {"a", {{"z", nullptr}, {"c", true}}}}).dump(), R"({"a":{"c":true,"z":null},"b":1})");
    same(json::parse(R"({"b":1,"a":2,"b":3})").dump(), R"({"a":2,"b":3})");
    same(json({{"a", 1}, {"a", 2}}).dump(), R"({"a":1})");
    same(json::parse(R"({"a":[1,{}],"b":[]})").dump(2), "{\n  \"a\": [\n    1,\n    {}\n  ],\n  \"b\": []\n}");
    for (const char* number : {"1.0", "0.1", "0.0001", "1e-05", "123456789012345.6", "1e+15", "1e+20", "1.5e-07", "-0.0", "2.5",
                               "18446744073709551615", "-9223372036854775808"})
        same(json::parse(number).dump(), number);
    same(json::parse("1e2").dump(), "100.0");
    for (const std::string text : {R"({"a":[1,"b"]})", "[]", "\xEF\xBB\xBF{}", "", "[1", R"({"a":1} x)", "[1]\n"})
        same(json::valid(std::string(text)) ? "valid" : "invalid",
             json::parse(text, nullptr, false).is_discarded() ? "invalid" : "valid");
    same(json::parse("-0").dump(), "0");
    same(json(std::string("\"\\/\b\f\n\r\t\x01\x7f", 10)).dump(), "\"\\\"\\\\/\\b\\f\\n\\r\\t\\u0001\x7f\"");
    same(json("\u00e9\U0001F600").dump(), "\"\u00e9\U0001F600\"");
    same(json("\u00e9\U0001F600").dump(-1, ' ', true), R"("\u00e9\ud83d\ude00")");
    std::ostringstream stream;
    stream << json::array({1, "x"});
    same(stream.str(), R"([1,"x"])");
}

void invalid_text() {
    const std::string broken = "a\xE2\x82"
                               "b\xFF";
    same(json(broken).dump(-1, ' ', false, json::error_handler_t::replace), "\"a\uFFFDb\uFFFD\"");
    same(error([&] {
             json(broken).dump();
         }),
         "[json.exception.type_error.316] invalid UTF-8 byte at index 3: 0x62");
    same(error([&] {
             json("a\xE2").dump();
         }),
         "[json.exception.type_error.316] incomplete UTF-8 string; last byte: 0xE2");
    for (const char* text :
         {"", "{", "[1,]", "{\"a\":1,}", "01", "1.", "nul", "\"\xC3\x28\"", "\"\\ud83d\"", "1 2", "// x\n1", "NaN", "1e999"})
        require(json::parse(text, nullptr, false).is_discarded(), std::string("refuses ") + text);
    require(error([] {
                json::parse("{\n x");
            }).rfind("[json.exception.parse_error.101] parse error at line 2, column 2: ", 0) == 0,
            "a parse error says where");
    require(json::parse(std::string("{}\0\0", 4)) == json::object(), "zeros after the text are ignored");
    require(json::parse("\xEF\xBB\xBF[1]").size() == 1, "a byte order mark is ignored");
    std::istringstream input(R"({"a":1})");
    require(json::parse(input)["a"] == 1 && input, "a stream read to its end is still good");
    std::string deep(100000, '[');
    require(json::parse(deep + std::string(100000, ']'), nullptr, false).is_discarded(), "refuses text nested too deep");
    require(json::parse(deep.substr(0, 1500) + std::string(1500, ']')).is_array(), "reads deep text");
}

void values() {
    const json data = json::parse(R"({"text":"x","n":-3,"u":7,"f":1.5,"yes":true,"none":null,"list":["a","b"]})");
    same(data["text"].get<std::string>(), "x");
    const std::string converted = data["text"];
    same(converted, "x");
    require(data["n"].get<int>() == -3 && data["u"].is_number_unsigned() && !data["n"].is_number_unsigned(), "integers");
    require(data["f"].get<int>() == 1 && data["yes"].get<int>() == 1 && data["f"].get<double>() == 1.5, "number conversions");
    require(data.value("missing", 5) == 5 && data.value("n", 5) == -3 && data.value("text", "y") == "x", "value()");
    require(data["list"].get<std::vector<std::string>>() == std::vector<std::string>{"a", "b"}, "vectors");
    require(json(std::map<std::string, int>{{"b", 1}, {"a", 2}}).dump() == R"({"a":2,"b":1})", "maps");
    require(json(std::set<std::string>{"b", "a"}).dump() == R"(["a","b"])", "sets");
    require(json(1) == json(1U) && json(1) == json(1.0) && json(1) != json("1") && data["text"] == "x", "comparison");
    same(error([&] {
             (void)data["n"].get<std::string>();
         }),
         "[json.exception.type_error.302] type must be string, but is number");
    same(error([&] {
             (void)data.value("text", 1);
         }),
         "[json.exception.type_error.302] type must be number, but is string");
    same(error([&] {
             (void)data.at("nope");
         }),
         "[json.exception.out_of_range.403] key 'nope' not found");
    same(error([&] {
             (void)data["list"].at(2);
         }),
         "[json.exception.out_of_range.401] array index 2 is out of range");
    same(error([&] {
             (void)data["n"].value("a", 1);
         }),
         "[json.exception.type_error.306] cannot use value() with number");
    require(!data["n"].contains("a") && data["none"].empty() && data["n"].size() == 1, "sizes");
}

void changes() {
    json object;
    object["m"] = 1;
    json& kept = object["m"];
    const auto found = object.find("m");
    for (const char* key : {"a", "z", "b", "y"})
        object[key] = key;
    kept = 2;
    require(object["m"] == 2 && found.key() == "m" && *found == 2, "a member stays in place when others are added");
    std::string keys;
    for (auto it = object.begin(); it != object.end();) {
        keys += it.key();
        it = it.key() == "b" ? object.erase(it) : std::next(it);
    }
    same(keys, "abmyz");
    require(!object.contains("b") && object.erase("a") == 1 && object.erase("a") == 0, "erase");
    for (auto& [key, value] : object.items())
        value = key + "!";
    same(object.dump(), R"({"m":"m!","y":"y!","z":"z!"})");
    json merged = {{"a", {{"x", 1}, {"y", 2}}}};
    merged.update({{"a", {{"y", 3}}}}, true);
    same(merged.dump(), R"({"a":{"x":1,"y":3}})");
    merged.update({{"a", 1}});
    same(merged.dump(), R"({"a":1})");

    json list = json::array({3, 1, 2});
    std::sort(list.begin(), list.end());
    list.push_back("x");
    list.insert(list.begin(), 0);
    const json more = json::array({8, 9});
    list.insert(list.end(), more.begin(), more.end());
    list.erase(1);
    same(list.dump(), R"([0,2,3,"x",8,9])");
    list.erase(list.begin() + 1, list.begin() + 4);
    same(list.dump(), "[0,8,9]");
    std::string indexes;
    for (const auto& [index, value] : list.items())
        indexes += index + "=" + value.dump() + " ";
    same(indexes, "0=0 1=8 2=9 ");
    list[5] = 1;
    same(list.dump(), "[0,8,9,null,null,1]");
    list.push_back(list);
    require(list.size() == 7 && list.back().size() == 6, "a list can take a copy of itself");
    json moved = std::move(list);
    require(list.is_null() && moved.size() == 7, "a moved value leaves null");
}
} // namespace

int main() {
    try {
        writes_the_same_bytes();
        invalid_text();
        values();
        changes();
    } catch (const std::exception& failure) {
        std::cerr << "FAIL: " << failure.what() << "\n";
        return 1;
    }
    std::cout << "PASS: JSON bytes, invalid text, values and changes\n";
    return 0;
}
