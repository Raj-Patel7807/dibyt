#pragma once

// Minimal JSON reader for test fixtures only (objects, arrays, strings without
// escapes beyond \" and \\, integers, true/false/null). Not for production input.

#include <cctype>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace dibyt::test {

struct JsonValue {
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

    Type type{Type::kNull};
    bool boolean{false};
    int64_t number{0};
    std::string string;
    std::vector<JsonValue> items;     // array elements, or object values
    std::vector<std::string> keys;    // object keys, parallel to items

    const JsonValue& at(std::string_view key) const {
        for (size_t i = 0; i < keys.size(); ++i) {
            if (keys[i] == key) {
                return items[i];
            }
        }
        throw std::runtime_error("missing key: " + std::string(key));
    }

    std::vector<std::string> strings() const {
        std::vector<std::string> out;
        for (const auto& v : items) {
            out.push_back(v.string);
        }
        return out;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string text) : text_(std::move(text)) {}

    JsonValue parse() {
        JsonValue v = value();
        skip_ws();
        if (pos_ != text_.size()) {
            fail("trailing data");
        }
        return v;
    }

private:
    std::string text_;
    size_t pos_{0};

    [[noreturn]] void fail(const char* what) const {
        throw std::runtime_error(std::string("json: ") + what + " at " + std::to_string(pos_));
    }

    void skip_ws() {
        while (pos_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[pos_]))) {
            ++pos_;
        }
    }

    char peek() {
        skip_ws();
        if (pos_ >= text_.size()) {
            fail("unexpected end");
        }
        return text_[pos_];
    }

    void expect(char c) {
        if (peek() != c) {
            fail("unexpected character");
        }
        ++pos_;
    }

    bool consume_literal(std::string_view lit) {
        if (text_.compare(pos_, lit.size(), lit) == 0) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    std::string string_literal() {
        expect('"');
        std::string out;
        while (pos_ < text_.size() && text_[pos_] != '"') {
            if (text_[pos_] == '\\' && pos_ + 1 < text_.size()) {
                ++pos_;
            }
            out.push_back(text_[pos_++]);
        }
        expect('"');
        return out;
    }

    JsonValue value() {
        JsonValue v;
        const char c = peek();
        if (c == '{') {
            v.type = JsonValue::Type::kObject;
            ++pos_;
            if (peek() != '}') {
                do {
                    v.keys.push_back(string_literal());
                    expect(':');
                    v.items.push_back(value());
                } while (peek() == ',' && ++pos_);
            }
            expect('}');
        } else if (c == '[') {
            v.type = JsonValue::Type::kArray;
            ++pos_;
            if (peek() != ']') {
                do {
                    v.items.push_back(value());
                } while (peek() == ',' && ++pos_);
            }
            expect(']');
        } else if (c == '"') {
            v.type = JsonValue::Type::kString;
            v.string = string_literal();
        } else if (consume_literal("true")) {
            v.type = JsonValue::Type::kBool;
            v.boolean = true;
        } else if (consume_literal("false")) {
            v.type = JsonValue::Type::kBool;
        } else if (consume_literal("null")) {
            v.type = JsonValue::Type::kNull;
        } else if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            v.type = JsonValue::Type::kNumber;
            size_t used = 0;
            v.number = std::stoll(text_.substr(pos_), &used);
            pos_ += used;
        } else {
            fail("unexpected value");
        }
        return v;
    }
};

inline JsonValue load_json_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open " + path);
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return JsonParser(ss.str()).parse();
}

} // namespace dibyt::test
