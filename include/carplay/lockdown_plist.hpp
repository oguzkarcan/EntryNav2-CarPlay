#ifndef CARPLAY_LOCKDOWN_PLIST_HPP
#define CARPLAY_LOCKDOWN_PLIST_HPP

// Apple Lockdown plist codec (UTF-8 XML plist encode/decode + bplist00 decode fallback)
// and 4-byte big-endian length-prefixed framing.
//
// Protocol reference (GPL-3.0):
//   DiPlay-main/shared/src/main/java/com/shilapi/xcertplay/transport/LockdownPlistChannel.kt
// Reimplemented cleanly in pure C++11 with strict bounds on message size, nesting, and entries.

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <utility>
#include <vector>

namespace carplay {
namespace lockdown {

static const size_t kLengthHeaderBytes = 4U;
static const size_t kDefaultMaxMessageBytes = 1024U * 1024U;
static const size_t kAbsoluteMaxMessageBytes = 4U * 1024U * 1024U;
static const size_t kMaxNestingDepth = 64U;
static const size_t kMaxDictEntries = 1024U;

class PlistValue {
public:
    enum Type {
        kDict = 0,
        kArray = 1,
        kString = 2,
        kInteger = 3,
        kBoolean = 4,
        kData = 5
    };

    typedef std::vector<std::pair<std::string, PlistValue> > DictEntries;
    typedef std::vector<PlistValue> ArrayEntries;

    PlistValue() : type_(kDict), int_val_(0), bool_val_(false) {}

    static PlistValue makeDict() { return PlistValue(); }
    static PlistValue makeArray(const ArrayEntries& items = ArrayEntries()) {
        PlistValue v;
        v.type_ = kArray;
        v.array_val_ = items;
        return v;
    }
    static PlistValue makeString(const std::string& s) {
        PlistValue v;
        v.type_ = kString;
        v.str_val_ = s;
        return v;
    }
    static PlistValue makeInt(int64_t n) {
        PlistValue v;
        v.type_ = kInteger;
        v.int_val_ = n;
        return v;
    }
    static PlistValue makeBool(bool b) {
        PlistValue v;
        v.type_ = kBoolean;
        v.bool_val_ = b;
        return v;
    }
    static PlistValue makeData(const std::vector<uint8_t>& bytes) {
        PlistValue v;
        v.type_ = kData;
        v.data_val_ = bytes;
        return v;
    }
    static PlistValue makeData(const uint8_t* ptr, size_t len) {
        PlistValue v;
        v.type_ = kData;
        if (ptr != NULL && len > 0U) {
            v.data_val_.assign(ptr, ptr + len);
        }
        return v;
    }

    Type type() const { return type_; }
    bool isDict() const { return type_ == kDict; }
    bool isArray() const { return type_ == kArray; }
    bool isString() const { return type_ == kString; }
    bool isInt() const { return type_ == kInteger; }
    bool isBool() const { return type_ == kBoolean; }
    bool isData() const { return type_ == kData; }

    void set(const std::string& key, const PlistValue& value);
    const PlistValue* find(const std::string& key) const;
    bool getString(const std::string& key, std::string& out) const;
    bool getInt(const std::string& key, int64_t& out) const;
    bool getBool(const std::string& key, bool& out) const;
    bool getData(const std::string& key, std::vector<uint8_t>& out) const;

    const DictEntries& asDict() const { return dict_val_; }
    const ArrayEntries& asArray() const { return array_val_; }
    const std::string& asString() const { return str_val_; }
    int64_t asInt() const { return int_val_; }
    bool asBool() const { return bool_val_; }
    const std::vector<uint8_t>& asData() const { return data_val_; }

private:
    Type type_;
    DictEntries dict_val_;
    ArrayEntries array_val_;
    std::string str_val_;
    int64_t int_val_;
    bool bool_val_;
    std::vector<uint8_t> data_val_;
};

/// Base64 utilities (standard RFC 4648; decoder ignores ASCII whitespace).
std::string base64Encode(const uint8_t* data, size_t len, size_t line_wrap = 0U);
bool base64Decode(const char* data, size_t len, std::vector<uint8_t>& out);

/// Encodes a root dictionary as UTF-8 XML plist (without 4-byte framing header).
bool encodeXmlPlist(const PlistValue& root_dict,
                    std::string& xml_out,
                    std::string* error_out = NULL);

/// Decodes either XML plist or Apple binary plist (`bplist00`) into a root dictionary.
bool decodePlist(const uint8_t* data,
                 size_t len,
                 PlistValue& root_dict_out,
                 std::string* error_out = NULL);

/// Encodes `[u32 BE length][UTF-8 XML plist]` frame for Lockdown.
bool encodeLockdownFrame(const PlistValue& root_dict,
                         std::vector<uint8_t>& frame_out,
                         std::string* error_out = NULL,
                         size_t max_message_bytes = kDefaultMaxMessageBytes);

/// Incremental Lockdown 4-byte length-prefixed plist frame decoder.
class LockdownFrameFramer {
public:
    explicit LockdownFrameFramer(size_t max_message_bytes = kDefaultMaxMessageBytes);

    void reset();
    void append(const uint8_t* data, size_t len);
    size_t bufferedBytes() const { return buffer_.size(); }

    /// Pops and decodes one root dictionary frame if complete.
    /// Sets `fatal_error = true` on invalid length or malformed plist payload.
    bool popMessage(PlistValue& dict_out, bool& fatal_error, std::string& error_out);

private:
    size_t max_message_bytes_;
    std::vector<uint8_t> buffer_;
};

}  // namespace lockdown
}  // namespace carplay

#endif  // CARPLAY_LOCKDOWN_PLIST_HPP
