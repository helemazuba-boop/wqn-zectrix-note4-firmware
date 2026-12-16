#pragma once
#include <cstddef>
#include <string_view>

namespace wqn::protocol::outbox::values {
// Shared exact value rules for wire receipts and retained recovery material.
// Preserve original bytes; UUID comparison alone folds ASCII hex case.
inline bool RequestId(std::string_view value)
{
    if (value.size() < 16 || value.size() > 64) return false;
    for (char c : value) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    return true;
}
inline bool Uuid(std::string_view value)
{
    if (value.size() != 36) return false;
    for (size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return false; }
        else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
inline bool SameUuid(std::string_view a, std::string_view b)
{
    if (!Uuid(a) || !Uuid(b)) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto lower = [](char c) { return c >= 'A' && c <= 'F' ? c + ('a' - 'A') : c; };
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}
// Authoritative Zod ISO profile: Gregorian date, seconds, optional fraction,
// Z or +/-HH:MM. Compare and retain exact original bytes.
inline bool Timestamp(std::string_view t)
{
    if (t.size() < 20) return false;
    const auto number = [&](size_t i, size_t n) {
        if (i > t.size() || n > t.size() - i) return -1;
        int value = 0;
        for (size_t j = 0; j < n; ++j) { char c = t[i+j]; if (c < '0' || c > '9') return -1; value = value*10+c-'0'; }
        return value;
    };
    int year = number(0, 4), month = number(5, 2), day = number(8, 2);
    int hour = number(11, 2), minute = number(14, 2);
    if (year < 0 || month < 1 || month > 12 || t[4] != '-' || t[7] != '-' || t[10] != 'T' ||
        t[13] != ':' || hour < 0 || hour > 23 || minute < 0 || minute > 59) return false;
    const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int maximum = days[month-1] + (month == 2 && year%4 == 0 && (year%100 != 0 || year%400 == 0) ? 1 : 0);
    if (day < 1 || day > maximum) return false;
    size_t i = 16;
    if (t[i] == ':') {
        int seconds = number(i+1, 2);
        if (seconds < 0 || seconds > 59) return false;
        i += 3;
        if (i < t.size() && t[i] == '.') {
            size_t start = ++i;
            while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
            if (i == start) return false;
        }
    } else return false;
    if (i >= t.size()) return false;
    if (t[i] == 'Z') return i+1 == t.size();
    return (t[i] == '+' || t[i] == '-') && t.size()-i == 6 &&
        number(i+1,2) >= 0 && number(i+1,2) <= 23 && t[i+3] == ':' &&
        number(i+4,2) >= 0 && number(i+4,2) <= 59;
}
} // namespace wqn::protocol::outbox::values
