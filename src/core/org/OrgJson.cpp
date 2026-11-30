#include "core/org/OrgJson.h"

#include <QSet>

namespace talq::org {

const JsonValue *JsonValue::member(QStringView key) const
{
    if (kind != Kind::Object)
        return nullptr;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (keys[i] == key)
            return &items[i];
    }
    return nullptr;
}

bool jsonDeeperThan(QStringView text, int limit)
{
    // Brackets inside strings do not count; the character after a backslash is
    // skipped (a quote included).
    int depth = 0;
    bool inString = false;
    qsizetype i = 0;
    while (i < text.size()) {
        const char16_t c = text[i].unicode();
        if (inString) {
            if (c == u'\\')
                ++i;
            else if (c == u'"')
                inString = false;
        } else if (c == u'"') {
            inString = true;
        } else if (c == u'[' || c == u'{') {
            ++depth;
            if (depth > limit)
                return true;
        } else if ((c == u']' || c == u'}') && depth > 0) {
            --depth;
        }
        ++i;
    }
    return false;
}

namespace {

class StrictReader
{
public:
    StrictReader(QStringView text, int maxDepth) : m_t(text), m_maxDepth(maxDepth) {}

    bool document(JsonValue *out)
    {
        skipSpace();
        if (!value(out, 0))
            return false;
        skipSpace();
        return m_i == m_t.size();   // nothing after the value
    }

private:
    QStringView m_t;
    qsizetype m_i = 0;
    int m_maxDepth = 0;

    // 0 at the end: never a character any rule below expects.
    char16_t peek() const { return m_i < m_t.size() ? m_t[m_i].unicode() : char16_t(0); }
    static bool isDigit(char16_t c) { return c >= u'0' && c <= u'9'; }

    void skipSpace()
    {
        while (m_i < m_t.size()) {
            const char16_t c = m_t[m_i].unicode();
            if (c != u' ' && c != u'\t' && c != u'\n' && c != u'\r')
                return;
            ++m_i;
        }
    }

    bool word(QStringView w)
    {
        if (!m_t.mid(m_i).startsWith(w))
            return false;
        m_i += w.size();
        return true;
    }

    bool value(JsonValue *out, int depth)
    {
        const char16_t c = peek();
        if (c == u'{')
            return object(out, depth + 1);
        if (c == u'[')
            return array(out, depth + 1);
        if (c == u'"') {
            out->kind = JsonValue::Kind::String;
            return string(&out->text);
        }
        if (c == u'-' || isDigit(c))
            return number(out);
        if (word(u"true")) {
            out->kind = JsonValue::Kind::True;
            return true;
        }
        if (word(u"false")) {
            out->kind = JsonValue::Kind::False;
            return true;
        }
        if (word(u"null")) {
            out->kind = JsonValue::Kind::Null;
            return true;
        }
        return false;
    }

    bool object(JsonValue *out, int depth)
    {
        if (depth > m_maxDepth)
            return false;
        out->kind = JsonValue::Kind::Object;
        ++m_i;
        skipSpace();
        if (peek() == u'}') {
            ++m_i;
            return true;
        }
        QSet<QString> seen;
        for (;;) {
            skipSpace();
            if (peek() != u'"')
                return false;
            QString key;
            if (!string(&key))
                return false;
            // A repeated key is refused: two readers could see different values.
            if (seen.contains(key))
                return false;
            seen.insert(key);
            skipSpace();
            if (peek() != u':')
                return false;
            ++m_i;
            skipSpace();
            JsonValue v;
            if (!value(&v, depth))
                return false;
            out->keys.push_back(key);
            out->items.push_back(std::move(v));
            skipSpace();
            if (peek() == u',') {
                ++m_i;
                continue;
            }
            if (peek() == u'}') {
                ++m_i;
                return true;
            }
            return false;
        }
    }

    bool array(JsonValue *out, int depth)
    {
        if (depth > m_maxDepth)
            return false;
        out->kind = JsonValue::Kind::Array;
        ++m_i;
        skipSpace();
        if (peek() == u']') {
            ++m_i;
            return true;
        }
        for (;;) {
            skipSpace();
            JsonValue v;
            if (!value(&v, depth))
                return false;
            out->items.push_back(std::move(v));
            skipSpace();
            if (peek() == u',') {
                ++m_i;
                continue;
            }
            if (peek() == u']') {
                ++m_i;
                return true;
            }
            return false;
        }
    }

    bool string(QString *out)
    {
        ++m_i;   // the opening quote
        QString s;
        qsizetype run = m_i;   // start of the plain run being read
        while (m_i < m_t.size()) {
            const char16_t c = m_t[m_i].unicode();
            if (c == u'"') {
                s.append(m_t.mid(run, m_i - run));
                ++m_i;
                *out = s;
                return true;
            }
            if (c < 0x20)
                return false;   // raw control character: JSON wants it escaped
            if (c != u'\\') {
                ++m_i;
                continue;
            }
            s.append(m_t.mid(run, m_i - run));
            ++m_i;
            const char16_t e = peek();
            ++m_i;
            switch (e) {
            case u'"': s.append(u'"'); break;
            case u'\\': s.append(u'\\'); break;
            case u'/': s.append(u'/'); break;
            case u'b': s.append(u'\b'); break;
            case u'f': s.append(u'\f'); break;
            case u'n': s.append(u'\n'); break;
            case u'r': s.append(u'\r'); break;
            case u't': s.append(u'\t'); break;
            case u'u': {
                if (m_i + 4 > m_t.size())
                    return false;
                char16_t code = 0;
                for (int k = 0; k < 4; ++k) {
                    const char16_t h = m_t[m_i + k].unicode();
                    int d = -1;
                    if (h >= u'0' && h <= u'9') d = h - u'0';
                    else if (h >= u'a' && h <= u'f') d = h - u'a' + 10;
                    else if (h >= u'A' && h <= u'F') d = h - u'A' + 10;
                    if (d < 0)
                        return false;
                    code = char16_t(code * 16 + d);
                }
                m_i += 4;
                s.append(QChar(code));   // a lone surrogate stays, as on Android
                break;
            }
            default:
                return false;   // unknown escape, or the end of the text
            }
            run = m_i;
        }
        return false;   // no closing quote
    }

    bool number(JsonValue *out)
    {
        const qsizetype start = m_i;
        if (peek() == u'-')
            ++m_i;
        if (peek() == u'0') {
            ++m_i;
        } else if (isDigit(peek())) {
            while (isDigit(peek()))
                ++m_i;
        } else {
            return false;
        }
        if (peek() == u'.') {
            ++m_i;
            if (!isDigit(peek()))
                return false;
            while (isDigit(peek()))
                ++m_i;
        }
        if (peek() == u'e' || peek() == u'E') {
            ++m_i;
            if (peek() == u'+' || peek() == u'-')
                ++m_i;
            if (!isDigit(peek()))
                return false;
            while (isDigit(peek()))
                ++m_i;
        }
        out->kind = JsonValue::Kind::Number;
        out->text = m_t.mid(start, m_i - start).toString();
        return true;
    }
};

} // namespace

std::optional<JsonValue> parseStrictJson(QStringView text, int maxDepth)
{
    JsonValue v;
    StrictReader reader(text, maxDepth);
    if (!reader.document(&v))
        return std::nullopt;
    return v;
}

} // namespace talq::org
