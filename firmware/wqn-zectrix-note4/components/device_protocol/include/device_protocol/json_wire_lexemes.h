#pragma once
#include <string_view>

namespace wqn::protocol {
// Strict lexical JSON forms before a structural/DOM parser. No allocation;
// keeps permissive durable legacy decoders unchanged.
inline bool StrictJsonLexemes(std::string_view text)
{
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto whitespace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    const auto delimiter = [&](size_t at) {
        return at == text.size() || whitespace(text[at]) || text[at] == ',' || text[at] == ']' || text[at] == '}';
    };
    size_t i = 0;
    while (i < text.size()) {
        char c = text[i];
        if (whitespace(c) || c == '{' || c == '}' || c == '[' || c == ']' || c == ',' || c == ':') { ++i; continue; }
        if (c == '"') {
            bool closed = false;
            for (++i; i < text.size(); ++i) {
                c = text[i];
                if (static_cast<unsigned char>(c) < 32) return false;
                if (c == '"') { ++i; closed = true; break; }
                if (c != '\\') continue;
                if (++i == text.size()) return false;
                c = text[i];
                if (c == 'u') {
                    if (text.size()-i < 5) return false;
                    for (size_t j = 1; j <= 4; ++j) {
                        char h = text[i+j];
                        if (!digit(h) && !(h >= 'a' && h <= 'f') && !(h >= 'A' && h <= 'F')) return false;
                    }
                    i += 4;
                } else if (c != '"' && c != '\\' && c != '/' && c != 'b' && c != 'f' && c != 'n' && c != 'r' && c != 't')
                    return false;
            }
            if (!closed) return false;
            continue;
        }
        if (c == '-' || digit(c)) {
            if (c == '-' && ++i == text.size()) return false;
            if (!digit(text[i])) return false;
            if (text[i] == '0') ++i;
            else while (i < text.size() && digit(text[i])) ++i;
            if (i < text.size() && text[i] == '.') {
                size_t start = ++i;
                while (i < text.size() && digit(text[i])) ++i;
                if (i == start) return false;
            }
            if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
                ++i;
                if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
                size_t start = i;
                while (i < text.size() && digit(text[i])) ++i;
                if (i == start) return false;
            }
            if (!delimiter(i)) return false;
            continue;
        }
        size_t length = text.substr(i,4) == "null" || text.substr(i,4) == "true" ? 4 :
            text.substr(i,5) == "false" ? 5 : 0;
        if (length == 0) return false;
        i += length;
        if (!delimiter(i)) return false;
    }
    return true;
}
} // namespace wqn::protocol
