#pragma once

// Strict RFC 8259 JSON for the brand envelope and payload. Numbers keep their text
// ("v" must be exactly 1); repeated keys and raw control characters are refused.

#include <QString>
#include <QStringView>

#include <optional>
#include <vector>

namespace talq::org {

struct JsonValue {
    enum class Kind { Object, Array, String, Number, True, False, Null };
    Kind kind = Kind::Null;
    // String: the decoded text. Number: the literal exactly as written.
    QString text;
    // Array: the elements. Object: the member values, parallel to keys.
    std::vector<JsonValue> items;
    std::vector<QString> keys;

    bool isString() const { return kind == Kind::String; }
    // The member named key, or nullptr (Object only; keys are unique).
    const JsonValue *member(QStringView key) const;
};

// Whether text nests arrays and objects deeper than limit: one pass, nothing
// built, run before the parse.
bool jsonDeeperThan(QStringView text, int limit);

// The value text holds, or nullopt when it is not strict JSON or nests deeper
// than maxDepth.
std::optional<JsonValue> parseStrictJson(QStringView text, int maxDepth);

} // namespace talq::org
