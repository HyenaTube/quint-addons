// SPDX-License-Identifier: GPL-3.0-or-later
// Small JSON value, parser and writer. Input is untrusted: depth is limited, UTF-8 is checked.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mb {

class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };
    using Member = std::pair<std::string, Json>;

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : type_(Type::Bool), bool_(b) {}
    Json(double n) : type_(Type::Number), num_(n) {}
    Json(int n) : Json(double(n)) {}
    Json(std::int64_t n) : Json(double(n)) {}
    Json(std::uint64_t n) : Json(double(n)) {}
    Json(std::string s) : type_(Type::String), str_(std::move(s)) {}
    Json(const char* s) : Json(std::string(s)) {}
    static Json array() { Json j; j.type_ = Type::Array; return j; }
    static Json object() { Json j; j.type_ = Type::Object; return j; }
    static Json object(std::vector<Member> members) { Json j = object(); j.obj_ = std::move(members); return j; }

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::Null; }
    bool isBool() const { return type_ == Type::Bool; }
    bool isNumber() const { return type_ == Type::Number; }
    bool isString() const { return type_ == Type::String; }
    bool isArray() const { return type_ == Type::Array; }
    bool isObject() const { return type_ == Type::Object; }
    // A whole number that a double holds exactly.
    bool isInteger() const;

    bool boolean() const { return bool_; }
    double number() const { return num_; }
    std::int64_t integer() const { return std::int64_t(num_); }
    const std::string& string() const { return str_; }
    const std::vector<Json>& items() const { return arr_; }
    std::vector<Json>& items() { return arr_; }
    const std::vector<Member>& members() const { return obj_; }

    const Json* find(std::string_view key) const;
    void set(std::string key, Json value);
    void push(Json value) { arr_.push_back(std::move(value)); }
    std::string dump() const;

    // Returns false and fills `error` when the text is not one valid JSON value.
    static bool parse(std::string_view text, Json& out, std::string& error);

private:
    void write(std::string& out) const;
    Type type_ = Type::Null;
    bool bool_ = false;
    double num_ = 0;
    std::string str_;
    std::vector<Json> arr_;
    std::vector<Member> obj_;
};

// Length in code points, or -1 when the text is not valid UTF-8.
long utf8Length(std::string_view s);

}  // namespace mb
