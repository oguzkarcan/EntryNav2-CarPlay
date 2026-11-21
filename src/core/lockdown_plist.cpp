#include "carplay/lockdown_plist.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "carplay/bplist_codec.hpp"

namespace carplay {
namespace lockdown {

namespace {

void setError(std::string* err, const std::string& msg) {
    if (err != NULL) {
        *err = msg;
    }
}

bool isWhitespace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

void appendXmlEscaped(const std::string& s, std::string& out) {
    for (size_t i = 0U; i < s.size(); ++i) {
        const char c = s[i];
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out.push_back(c); break;
        }
    }
}

bool appendXmlValue(const PlistValue& v, size_t depth, std::string& out, std::string* err) {
    if (depth > kMaxNestingDepth) {
        setError(err, "plist nesting exceeds limit");
        return false;
    }
    switch (v.type()) {
        case PlistValue::kDict: {
            const PlistValue::DictEntries& entries = v.asDict();
            if (entries.size() > kMaxDictEntries) {
                setError(err, "plist dictionary exceeds entry limit");
                return false;
            }
            out += "<dict>";
            for (size_t i = 0U; i < entries.size(); ++i) {
                out += "<key>";
                appendXmlEscaped(entries[i].first, out);
                out += "</key>";
                if (!appendXmlValue(entries[i].second, depth + 1U, out, err)) {
                    return false;
                }
            }
            out += "</dict>";
            return true;
        }
        case PlistValue::kArray: {
            const PlistValue::ArrayEntries& items = v.asArray();
            if (items.size() > kMaxDictEntries) {
                setError(err, "plist array exceeds entry limit");
                return false;
            }
            out += "<array>";
            for (size_t i = 0U; i < items.size(); ++i) {
                if (!appendXmlValue(items[i], depth + 1U, out, err)) {
                    return false;
                }
            }
            out += "</array>";
            return true;
        }
        case PlistValue::kString:
            out += "<string>";
            appendXmlEscaped(v.asString(), out);
            out += "</string>";
            return true;
        case PlistValue::kInteger: {
            std::ostringstream oss;
            oss << "<integer>" << v.asInt() << "</integer>";
            out += oss.str();
            return true;
        }
        case PlistValue::kBoolean:
            out += (v.asBool() ? "<true/>" : "<false/>");
            return true;
        case PlistValue::kData: {
            out += "<data>";
            const std::vector<uint8_t>& bytes = v.asData();
            out += base64Encode(bytes.empty() ? NULL : &bytes[0], bytes.size(), 0U);
            out += "</data>";
            return true;
        }
    }
    return false;
}

bool convertBplistValue(const bplist::Value& src,
                        size_t depth,
                        PlistValue& dst,
                        std::string* err) {
    if (depth > kMaxNestingDepth) {
        setError(err, "bplist nesting exceeds limit");
        return false;
    }
    switch (src.type()) {
        case bplist::Value::TYPE_BOOL:
            dst = PlistValue::makeBool(src.asBool());
            return true;
        case bplist::Value::TYPE_INT:
            dst = PlistValue::makeInt(src.asInt());
            return true;
        case bplist::Value::TYPE_UINT64:
            dst = PlistValue::makeInt(static_cast<int64_t>(src.asUInt()));
            return true;
        case bplist::Value::TYPE_STRING:
            dst = PlistValue::makeString(src.asString());
            return true;
        case bplist::Value::TYPE_DATA:
            dst = PlistValue::makeData(src.asData());
            return true;
        case bplist::Value::TYPE_ARRAY: {
            const bplist::Value::Array& arr = src.asArray();
            PlistValue::ArrayEntries out;
            out.reserve(arr.size());
            for (size_t i = 0U; i < arr.size(); ++i) {
                PlistValue child;
                if (!convertBplistValue(arr[i], depth + 1U, child, err)) {
                    return false;
                }
                out.push_back(child);
            }
            dst = PlistValue::makeArray(out);
            return true;
        }
        case bplist::Value::TYPE_DICT: {
            const bplist::Value::Dict& d = src.asDict();
            PlistValue out = PlistValue::makeDict();
            for (size_t i = 0U; i < d.size(); ++i) {
                PlistValue child;
                if (!convertBplistValue(d[i].second, depth + 1U, child, err)) {
                    return false;
                }
                out.set(d[i].first, child);
            }
            dst = out;
            return true;
        }
        default:
            setError(err, "unsupported bplist value type in Lockdown message");
            return false;
    }
}

class XmlReader {
public:
    XmlReader(const char* data, size_t len) : s_(data), len_(len), pos_(0U) {}

    bool parseRoot(PlistValue& root_dict_out, std::string* err) {
        skipProlog();
        std::string tag;
        bool self_closing = false;
        if (!readOpenTag(tag, self_closing) || tag != "plist" || self_closing) {
            setError(err, "Lockdown plist root must be <plist>");
            return false;
        }
        skipWsAndComments();
        if (!readValue(0U, root_dict_out, err)) {
            return false;
        }
        if (!root_dict_out.isDict()) {
            setError(err, "Lockdown plist root value must be <dict>");
            return false;
        }
        skipWsAndComments();
        if (!readCloseTag(tag) || tag != "plist") {
            setError(err, "missing closing </plist>");
            return false;
        }
        skipWsAndComments();
        if (pos_ != len_) {
            setError(err, "unexpected trailing content after </plist>");
            return false;
        }
        return true;
    }

private:
    void skipWs() {
        while (pos_ < len_ && isWhitespace(s_[pos_])) {
            ++pos_;
        }
    }

    bool startsWith(const char* lit) const {
        const size_t n = std::strlen(lit);
        return (len_ - pos_ >= n) && std::memcmp(s_ + pos_, lit, n) == 0;
    }

    void skipWsAndComments() {
        while (pos_ < len_) {
            skipWs();
            if (startsWith("<!--")) {
                pos_ += 4U;
                bool closed = false;
                while (pos_ + 2U < len_) {
                    if (s_[pos_] == '-' && s_[pos_ + 1U] == '-' && s_[pos_ + 2U] == '>') {
                        pos_ += 3U;
                        closed = true;
                        break;
                    }
                    ++pos_;
                }
                if (!closed) {
                    pos_ = len_;
                    return;
                }
                continue;
            }
            break;
        }
    }

    void skipProlog() {
        while (pos_ < len_) {
            skipWsAndComments();
            if (startsWith("<?")) {
                pos_ += 2U;
                while (pos_ + 1U < len_ && !(s_[pos_] == '?' && s_[pos_ + 1U] == '>')) {
                    ++pos_;
                }
                pos_ = (pos_ + 1U < len_) ? (pos_ + 2U) : len_;
                continue;
            }
            if (startsWith("<!DOCTYPE")) {
                pos_ += 9U;
                while (pos_ < len_ && s_[pos_] != '>') {
                    ++pos_;
                }
                if (pos_ < len_) {
                    ++pos_;
                }
                continue;
            }
            break;
        }
    }

    bool readTagName(std::string& name_out) {
        name_out.clear();
        while (pos_ < len_) {
            const char c = s_[pos_];
            if (isWhitespace(c) || c == '>' || c == '/') {
                break;
            }
            name_out.push_back(c);
            ++pos_;
        }
        return !name_out.empty();
    }

    bool readOpenTag(std::string& name_out, bool& self_closing) {
        skipWsAndComments();
        self_closing = false;
        if (pos_ >= len_ || s_[pos_] != '<') {
            return false;
        }
        if (pos_ + 1U < len_ && s_[pos_ + 1U] == '/') {
            return false;
        }
        ++pos_;
        if (!readTagName(name_out)) {
            return false;
        }
        // Skip attributes cleanly.
        char quote = '\0';
        while (pos_ < len_) {
            const char c = s_[pos_];
            if (quote != '\0') {
                if (c == quote) {
                    quote = '\0';
                }
                ++pos_;
                continue;
            }
            if (c == '"' || c == '\'') {
                quote = c;
                ++pos_;
                continue;
            }
            if (c == '/' && pos_ + 1U < len_ && s_[pos_ + 1U] == '>') {
                self_closing = true;
                pos_ += 2U;
                return true;
            }
            if (c == '>') {
                ++pos_;
                return true;
            }
            ++pos_;
        }
        return false;
    }

    bool readCloseTag(std::string& name_out) {
        skipWsAndComments();
        if (pos_ + 2U >= len_ || s_[pos_] != '<' || s_[pos_ + 1U] != '/') {
            return false;
        }
        pos_ += 2U;
        if (!readTagName(name_out)) {
            return false;
        }
        skipWs();
        if (pos_ >= len_ || s_[pos_] != '>') {
            return false;
        }
        ++pos_;
        return true;
    }

    bool peekIsCloseTag(const char* name) {
        const size_t saved = pos_;
        skipWsAndComments();
        const size_t n = std::strlen(name);
        const bool match = (len_ - pos_ >= 2U + n + 1U) &&
                           s_[pos_] == '<' && s_[pos_ + 1U] == '/' &&
                           std::memcmp(s_ + pos_ + 2U, name, n) == 0 &&
                           (isWhitespace(s_[pos_ + 2U + n]) || s_[pos_ + 2U + n] == '>');
        pos_ = saved;
        return match;
    }

    bool readElementText(const char* expected_close_tag, std::string& text_out, std::string* err) {
        text_out.clear();
        while (pos_ < len_) {
            if (s_[pos_] == '<') {
                if (startsWith("<![CDATA[")) {
                    pos_ += 9U;
                    bool closed = false;
                    while (pos_ + 2U < len_) {
                        if (s_[pos_] == ']' && s_[pos_ + 1U] == ']' && s_[pos_ + 2U] == '>') {
                            pos_ += 3U;
                            closed = true;
                            break;
                        }
                        text_out.push_back(s_[pos_++]);
                    }
                    if (!closed) {
                        setError(err, "unterminated CDATA in Lockdown plist");
                        return false;
                    }
                    continue;
                }
                std::string close_name;
                if (!readCloseTag(close_name) || close_name != expected_close_tag) {
                    setError(err, std::string("unexpected tag inside <") + expected_close_tag + ">");
                    return false;
                }
                return true;
            }
            if (s_[pos_] == '&') {
                const size_t semi = findSemi(pos_ + 1U);
                if (semi == std::string::npos) {
                    setError(err, "unterminated XML entity in Lockdown plist");
                    return false;
                }
                const std::string ent(s_ + pos_ + 1U, semi - (pos_ + 1U));
                if (ent == "amp") {
                    text_out.push_back('&');
                } else if (ent == "lt") {
                    text_out.push_back('<');
                } else if (ent == "gt") {
                    text_out.push_back('>');
                } else if (ent == "quot") {
                    text_out.push_back('"');
                } else if (ent == "apos") {
                    text_out.push_back('\'');
                } else if (!ent.empty() && ent[0] == '#') {
                    unsigned long cp = 0UL;
                    char* end = NULL;
                    if (ent.size() > 1U && (ent[1] == 'x' || ent[1] == 'X')) {
                        cp = std::strtoul(ent.c_str() + 2, &end, 16);
                    } else {
                        cp = std::strtoul(ent.c_str() + 1, &end, 10);
                    }
                    if (end == NULL || *end != '\0' || cp == 0UL || cp > 0x7fUL) {
                        setError(err, "unsupported numeric XML entity in Lockdown plist");
                        return false;
                    }
                    text_out.push_back(static_cast<char>(cp));
                } else {
                    setError(err, "unknown XML entity in Lockdown plist");
                    return false;
                }
                pos_ = semi + 1U;
                continue;
            }
            text_out.push_back(s_[pos_++]);
        }
        setError(err, std::string("unexpected EOF inside <") + expected_close_tag + ">");
        return false;
    }

    size_t findSemi(size_t start) const {
        const size_t limit = (start + 16U < len_) ? (start + 16U) : len_;
        for (size_t i = start; i < limit; ++i) {
            if (s_[i] == ';') {
                return i;
            }
            if (s_[i] == '<' || s_[i] == '&') {
                return std::string::npos;
            }
        }
        return std::string::npos;
    }

    bool readValue(size_t depth, PlistValue& out, std::string* err) {
        if (depth > kMaxNestingDepth) {
            setError(err, "Lockdown plist nesting exceeds limit");
            return false;
        }
        std::string tag;
        bool self_closing = false;
        if (!readOpenTag(tag, self_closing)) {
            setError(err, "expected XML plist value tag");
            return false;
        }

        if (tag == "true" || tag == "false") {
            const bool val = (tag == "true");
            if (!self_closing) {
                std::string close_name;
                if (!readCloseTag(close_name) || close_name != tag) {
                    setError(err, std::string("non-empty <") + tag + "> element");
                    return false;
                }
            }
            out = PlistValue::makeBool(val);
            return true;
        }

        if (tag == "string") {
            if (self_closing) {
                out = PlistValue::makeString(std::string());
                return true;
            }
            std::string txt;
            if (!readElementText("string", txt, err)) {
                return false;
            }
            out = PlistValue::makeString(txt);
            return true;
        }

        if (tag == "data") {
            if (self_closing) {
                out = PlistValue::makeData(NULL, 0U);
                return true;
            }
            std::string txt;
            if (!readElementText("data", txt, err)) {
                return false;
            }
            std::vector<uint8_t> bytes;
            if (!base64Decode(txt.data(), txt.size(), bytes)) {
                setError(err, "invalid base64 in Lockdown plist <data>");
                return false;
            }
            out = PlistValue::makeData(bytes);
            return true;
        }

        if (tag == "integer") {
            if (self_closing) {
                setError(err, "empty <integer> element");
                return false;
            }
            std::string txt;
            if (!readElementText("integer", txt, err)) {
                return false;
            }
            size_t b = 0U;
            while (b < txt.size() && isWhitespace(txt[b])) ++b;
            size_t e = txt.size();
            while (e > b && isWhitespace(txt[e - 1U])) --e;
            const std::string trimmed = txt.substr(b, e - b);
            if (trimmed.empty()) {
                setError(err, "invalid integer in Lockdown plist");
                return false;
            }
            char* end = NULL;
            errno = 0;
            const long long val = std::strtoll(trimmed.c_str(), &end, 10);
            if (errno != 0 || end == trimmed.c_str() || *end != '\0') {
                setError(err, "invalid integer in Lockdown plist");
                return false;
            }
            out = PlistValue::makeInt(static_cast<int64_t>(val));
            return true;
        }

        if (tag == "dict") {
            out = PlistValue::makeDict();
            if (self_closing) {
                return true;
            }
            size_t count = 0U;
            while (!peekIsCloseTag("dict")) {
                if (count >= kMaxDictEntries) {
                    setError(err, "Lockdown plist dict exceeds entry limit");
                    return false;
                }
                std::string key_tag;
                bool key_sc = false;
                if (!readOpenTag(key_tag, key_sc) || key_tag != "key" || key_sc) {
                    setError(err, "expected <key> in Lockdown plist <dict>");
                    return false;
                }
                std::string key_name;
                if (!readElementText("key", key_name, err)) {
                    return false;
                }
                if (out.find(key_name) != NULL) {
                    setError(err, std::string("duplicate Lockdown plist key '") + key_name + "'");
                    return false;
                }
                PlistValue entry_val;
                if (!readValue(depth + 1U, entry_val, err)) {
                    return false;
                }
                out.set(key_name, entry_val);
                ++count;
            }
            std::string close_name;
            if (!readCloseTag(close_name) || close_name != "dict") {
                setError(err, "missing closing </dict>");
                return false;
            }
            return true;
        }

        if (tag == "array") {
            PlistValue::ArrayEntries items;
            if (self_closing) {
                out = PlistValue::makeArray(items);
                return true;
            }
            while (!peekIsCloseTag("array")) {
                if (items.size() >= kMaxDictEntries) {
                    setError(err, "Lockdown plist array exceeds entry limit");
                    return false;
                }
                PlistValue elem;
                if (!readValue(depth + 1U, elem, err)) {
                    return false;
                }
                items.push_back(elem);
            }
            std::string close_name;
            if (!readCloseTag(close_name) || close_name != "array") {
                setError(err, "missing closing </array>");
                return false;
            }
            out = PlistValue::makeArray(items);
            return true;
        }

        setError(err, std::string("unsupported Lockdown plist tag <") + tag + ">");
        return false;
    }

    const char* s_;
    size_t len_;
    size_t pos_;
};

int base64CharVal(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return (c - 'a') + 26;
    if (c >= '0' && c <= '9') return (c - '0') + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

}  // namespace

// ------------------------------------------------------------------------------------------------
// PlistValue
// ------------------------------------------------------------------------------------------------

void PlistValue::set(const std::string& key, const PlistValue& value) {
    if (type_ != kDict) {
        type_ = kDict;
        dict_val_.clear();
    }
    for (size_t i = 0U; i < dict_val_.size(); ++i) {
        if (dict_val_[i].first == key) {
            dict_val_[i].second = value;
            return;
        }
    }
    dict_val_.push_back(std::make_pair(key, value));
}

const PlistValue* PlistValue::find(const std::string& key) const {
    if (type_ != kDict) {
        return NULL;
    }
    for (size_t i = 0U; i < dict_val_.size(); ++i) {
        if (dict_val_[i].first == key) {
            return &dict_val_[i].second;
        }
    }
    return NULL;
}

bool PlistValue::getString(const std::string& key, std::string& out) const {
    const PlistValue* v = find(key);
    if (v == NULL || !v->isString()) {
        return false;
    }
    out = v->asString();
    return true;
}

bool PlistValue::getInt(const std::string& key, int64_t& out) const {
    const PlistValue* v = find(key);
    if (v == NULL || !v->isInt()) {
        return false;
    }
    out = v->asInt();
    return true;
}

bool PlistValue::getBool(const std::string& key, bool& out) const {
    const PlistValue* v = find(key);
    if (v == NULL || !v->isBool()) {
        return false;
    }
    out = v->asBool();
    return true;
}

bool PlistValue::getData(const std::string& key, std::vector<uint8_t>& out) const {
    const PlistValue* v = find(key);
    if (v == NULL || !v->isData()) {
        return false;
    }
    out = v->asData();
    return true;
}

// ------------------------------------------------------------------------------------------------
// Base64
// ------------------------------------------------------------------------------------------------

std::string base64Encode(const uint8_t* data, size_t len, size_t line_wrap) {
    static const char kAlpha[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (data == NULL || len == 0U) {
        return std::string();
    }
    std::string out;
    out.reserve(((len + 2U) / 3U) * 4U + (line_wrap > 0U ? len / line_wrap + 4U : 0U));
    size_t col = 0U;
    for (size_t i = 0U; i < len; i += 3U) {
        const uint32_t b0 = data[i];
        const bool has1 = (i + 1U < len);
        const bool has2 = (i + 2U < len);
        const uint32_t b1 = has1 ? data[i + 1U] : 0U;
        const uint32_t b2 = has2 ? data[i + 2U] : 0U;
        const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;

        const char quad[4] = {
            kAlpha[(triple >> 18) & 0x3fU],
            kAlpha[(triple >> 12) & 0x3fU],
            has1 ? kAlpha[(triple >> 6) & 0x3fU] : '=',
            has2 ? kAlpha[triple & 0x3fU] : '='
        };
        for (size_t k = 0U; k < 4U; ++k) {
            if (line_wrap > 0U && col == line_wrap) {
                out.push_back('\n');
                col = 0U;
            }
            out.push_back(quad[k]);
            ++col;
        }
    }
    return out;
}

bool base64Decode(const char* data, size_t len, std::vector<uint8_t>& out) {
    out.clear();
    if (data == NULL || len == 0U) {
        return true;
    }
    uint32_t accum = 0U;
    int bits = 0;
    int pad_count = 0;
    for (size_t i = 0U; i < len; ++i) {
        const char c = data[i];
        if (isWhitespace(c)) {
            continue;
        }
        if (c == '=') {
            ++pad_count;
            continue;
        }
        if (pad_count > 0) {
            return false;
        }
        const int v = base64CharVal(c);
        if (v < 0) {
            return false;
        }
        accum = (accum << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((accum >> bits) & 0xffU));
        }
    }
    if (pad_count > 2) {
        out.clear();
        return false;
    }
    if (bits >= 6) {
        out.clear();
        return false;
    }
    return true;
}

// ------------------------------------------------------------------------------------------------
// Plist Encode / Decode & Framing
// ------------------------------------------------------------------------------------------------

bool encodeXmlPlist(const PlistValue& root_dict, std::string& xml_out, std::string* error_out) {
    xml_out.clear();
    if (!root_dict.isDict()) {
        setError(error_out, "Lockdown plist root must be a dictionary");
        return false;
    }
    xml_out =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\">";
    if (!appendXmlValue(root_dict, 0U, xml_out, error_out)) {
        xml_out.clear();
        return false;
    }
    xml_out += "</plist>";
    return true;
}

bool decodePlist(const uint8_t* data,
                 size_t len,
                 PlistValue& root_dict_out,
                 std::string* error_out) {
    if (data == NULL || len == 0U) {
        setError(error_out, "empty Lockdown plist buffer");
        return false;
    }
    if (len >= 8U && std::memcmp(data, "bplist00", 8U) == 0) {
        bplist::Value bv;
        if (!bplist::decode(data, len, bv, error_out)) {
            return false;
        }
        if (!bv.isDict()) {
            setError(error_out, "bplist root is not a dictionary");
            return false;
        }
        return convertBplistValue(bv, 0U, root_dict_out, error_out);
    }
    XmlReader reader(reinterpret_cast<const char*>(data), len);
    return reader.parseRoot(root_dict_out, error_out);
}

bool encodeLockdownFrame(const PlistValue& root_dict,
                         std::vector<uint8_t>& frame_out,
                         std::string* error_out,
                         size_t max_message_bytes) {
    frame_out.clear();
    std::string xml;
    if (!encodeXmlPlist(root_dict, xml, error_out)) {
        return false;
    }
    if (xml.empty() || xml.size() > max_message_bytes || xml.size() > kAbsoluteMaxMessageBytes) {
        setError(error_out, "Lockdown plist frame exceeds maximum size");
        return false;
    }
    frame_out.resize(kLengthHeaderBytes + xml.size());
    const uint32_t len32 = static_cast<uint32_t>(xml.size());
    frame_out[0] = static_cast<uint8_t>((len32 >> 24) & 0xffU);
    frame_out[1] = static_cast<uint8_t>((len32 >> 16) & 0xffU);
    frame_out[2] = static_cast<uint8_t>((len32 >> 8) & 0xffU);
    frame_out[3] = static_cast<uint8_t>(len32 & 0xffU);
    std::memcpy(&frame_out[kLengthHeaderBytes], xml.data(), xml.size());
    return true;
}

LockdownFrameFramer::LockdownFrameFramer(size_t max_message_bytes)
    : max_message_bytes_(
          (max_message_bytes == 0U || max_message_bytes > kAbsoluteMaxMessageBytes)
              ? kAbsoluteMaxMessageBytes
              : max_message_bytes) {}

void LockdownFrameFramer::reset() {
    buffer_.clear();
}

void LockdownFrameFramer::append(const uint8_t* data, size_t len) {
    if (data != NULL && len > 0U) {
        buffer_.insert(buffer_.end(), data, data + len);
    }
}

bool LockdownFrameFramer::popMessage(PlistValue& dict_out, bool& fatal_error, std::string& error_out) {
    fatal_error = false;
    error_out.clear();

    if (buffer_.size() < kLengthHeaderBytes) {
        return false;
    }
    const uint32_t msg_len = (static_cast<uint32_t>(buffer_[0]) << 24) |
                             (static_cast<uint32_t>(buffer_[1]) << 16) |
                             (static_cast<uint32_t>(buffer_[2]) << 8) |
                             static_cast<uint32_t>(buffer_[3]);
    if (msg_len == 0U || msg_len > max_message_bytes_) {
        std::ostringstream oss;
        oss << "invalid Lockdown plist frame length " << msg_len;
        error_out = oss.str();
        fatal_error = true;
        return false;
    }
    if (buffer_.size() < kLengthHeaderBytes + msg_len) {
        return false;
    }
    const bool ok = decodePlist(&buffer_[kLengthHeaderBytes], msg_len, dict_out, &error_out);
    buffer_.erase(buffer_.begin(),
                  buffer_.begin() + static_cast<ptrdiff_t>(kLengthHeaderBytes + msg_len));
    if (!ok) {
        fatal_error = true;
        return false;
    }
    return true;
}

}  // namespace lockdown
}  // namespace carplay
