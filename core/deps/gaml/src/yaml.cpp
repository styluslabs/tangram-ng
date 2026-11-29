#include "yaml.h"
#include <stdlib.h>
#include <string.h>
#include <climits>
#include <vector>
#include <utility>
#include <algorithm>
#include <fstream>
#include <sstream>
#ifdef GAML_DOUBLE_CONV
#include "double-conversion.h"
#endif

// based on https://github.com/vivkin/gason

// Why this was written:
// 1. NIH syndrome
// 2. data race in tangrams/yaml-cpp causing crashes (due to custom, non-atomic ref counting)
//  - upstream yaml-cpp uses shared_ptr instead and probably would have fixed the issue, but
//   divergence between branches may have made swapping it in difficult
// 3. significant reduction in LOC by replacing yaml-cpp and rapidjson

#ifndef GAML_LOG
#define GAML_LOG(msg, ...) do { fprintf(stderr, msg, ## __VA_ARGS__); } while (0)
#endif

namespace YAML {

// helper fns

static inline bool isspace(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

static inline bool isblank(char c) { return c == ' ' || c == '\t'; }

static inline bool isdelim(char c) {
    return c == ',' || c == ':' || c == ']' || c == '}' || isspace(c) || c == '#' || !c;
}

static inline bool isflowdelim(char c) {
    return c == ',' || c == ']' || c == '}' || c == '[' || c == '{';
}

// YAML allows newlines in unquoted strings, but we don't
static inline bool isendscalar(char c, char d) {
    return c == '\r' || c == '\n' || (c == ':' && isspace(d)) || (d == '#' && isspace(c));
}

// "- " (or "-" at end of input) at s
static inline bool isarrayitem(const char* s, const char* ends) { return s < ends && *s == '-' && (s+1 == ends || isspace(s[1])); }

// document start marker "---"
static inline bool isdocstart(const char* s, const char* ends) {
    return s+3 <= ends && s[0] == '-' && s[1] == '-' && s[2] == '-' && (s+3 == ends || isspace(s[3]));
}

// ':' followed by space or end of input
static inline bool iskeydelim(const char* s, const char* ends) { return s < ends && *s == ':' && (s+1 == ends || isspace(s[1])); }

static inline bool isdigit(char c) { return c >= '0' && c <= '9'; }

static inline bool isxdigit(char c) {
    return (c >= '0' && c <= '9') || ((c & ~' ') >= 'A' && (c & ~' ') <= 'F');
}

static inline int char2int(char c) {
    if (c <= '9')
        return c - '0';
    return (c & ~' ') - 'A' + 10;
}

// correctly rounded: up to 15 digits w/o exponent are exact as an integer, so m / 10^k is exact w/ one division
//  (Clinger's fast path); otherwise use double-conversion or strtod (note strtod is locale dependent)
static double string2double(const char *s, char **endptr) {
    static const double pow10[] = {1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    const char* p = s + (*s == '-');
    uint64_t m = 0;
    int ndigits = 0, nfrac = 0;
    for (; isdigit(*p); ++p, ++ndigits) { m = m*10 + (*p - '0'); }
    if (*p == '.') {
        for (++p; isdigit(*p); ++p, ++ndigits, ++nfrac) { m = m*10 + (*p - '0'); }
    }
    if (ndigits > 0 && ndigits <= 15 && *p != 'e' && *p != 'E') {
        *endptr = (char*)p;
        return (*s == '-' ? -1 : 1) * (m / pow10[nfrac]);
    }
#ifdef GAML_DOUBLE_CONV
    using namespace double_conversion;
    static const StringToDoubleConverter S2D(StringToDoubleConverter::ALLOW_TRAILING_JUNK, 0.0, 0.0, nullptr, nullptr);
    int processed = 0;
    double result = S2D.StringToDouble(s, int(strlen(s)), &processed);
    *endptr = (char*)s + processed;
    return result;
#else
    return strtod(s, endptr);
#endif
}

// float to string is non-trivial
// maybe use github.com/abolz/Drachennest (dragonbox) or github.com/miloyip/dtoa-benchmark
static std::string double2string(double f, unsigned int prec = 16) {
#ifdef GAML_DOUBLE_CONV
    using namespace double_conversion;
    static DoubleToStringConverter D2S(
        DoubleToStringConverter::UNIQUE_ZERO | DoubleToStringConverter::EMIT_POSITIVE_EXPONENT_SIGN,
        "inf", "nan", 'e', -6, 21, 6, 0);

    char buffer[256];
    StringBuilder builder(buffer, 256);
    D2S.ToShortest(f, &builder);
    return std::string(builder.Finalize());
#else
    char buff[64];
    snprintf(buff, 64, "%.15g", f);
    if (strtod(buff, nullptr) != f) { snprintf(buff, 64, "%.17g", f); }
    return std::string(buff);
#endif
}

// line folding for '>' block scalar: break between two lines becomes a space; break followed by empty
//  lines is dropped (each empty line gives a '\n'); breaks next to more indented lines are kept
static std::string foldBlock(const std::string& s) {
    size_t end = s.find_last_not_of('\n');
    if (end == std::string::npos) { return s; }
    std::string res;
    size_t linebeg = 0;
    for (size_t ii = 0; ii < s.size(); ++ii) {
        char c = s[ii];
        if (c == '\n' && ii < end && ii > linebeg) {  // break after non-empty line, w/ more content after
            bool spaced = isblank(s[linebeg]) || isblank(s[ii+1]);
            if (spaced) { res.push_back('\n'); }
            else if (s[ii+1] != '\n') { res.push_back(' '); }
        } else {
            res.push_back(c);
        }
        if (c == '\n') { linebeg = ii + 1; }
    }
    return res;
}

static inline ListNode* insertAfter(ListNode* tail, ListNode* node) {
    if (!tail) { return node->next = node; }
    node->next = tail->next;
    tail->next = node;
    return node;
}

static inline Node listToValue(Tag tag, ListNode* tail) {
    if (tail) {
        auto head = tail->next;
        tail->next = nullptr;
        return Node(tag, head);
    }
    return Node(tag, nullptr);
}

// Node

static Node UNDEFINED_VALUE(Tag::UNDEFINED);
static Node INVALID_VALUE(Tag::INVALID);

Node::Node(std::string&& s, Tag flags) : strVal(std::move(s)), flags_(flags) {
    if (getTag() == Tag::UNDEFINED) { flags_ = flags | Tag::STRING; }
}

Node::Node(std::initializer_list<InitPair> items) {
    ListNode* tail = nullptr;
    for (auto& item : items) {
        tail = insertAfter(tail, new ListNode{item.val.clone(), nullptr, item.key});
    }
    *this = listToValue(Tag::OBJECT, tail);
}

Node Array(std::initializer_list<Node> items) {
    ListNode* tail = nullptr;
    for (auto& item : items) {
        tail = insertAfter(tail, new ListNode{item.clone(), nullptr, {}});
    }
    return listToValue(Tag::ARRAY, tail);
}

Node::~Node() {
    if (getTag() == Tag::ARRAY || getTag() == Tag::OBJECT) {
        while (pval_) { delete std::exchange(pval_, pval_->next);  }
    }
}

ConstPairItems Node::const_pairs() const { return ConstPairItems{getNode()}; }
ConstPairItems Node::pairs() const { return const_pairs(); }
PairItems Node::pairs() { return PairItems{getNode()}; }
ListItems Node::items() const { return ListItems{getNode()}; }

Node& Node::operator=(Node&& b) {
    if(this == &UNDEFINED_VALUE || this == &INVALID_VALUE) { assert(false); return *this; }
    std::swap(pval_, b.pval_);
    std::swap(flags_, b.flags_);
    std::swap(strVal, b.strVal);
    return *this;
}

Node Node::clone() const {
    if (!getNode()) {
        Node res(flags_);
        res.strVal = strVal;
        res.fval_ = fval_;
        return res;
    }
    ListNode* tail = nullptr;
    for (auto item : items()) {
        tail = insertAfter(tail, new ListNode{item->value.clone(), nullptr, item->key.clone()});
    }
    return listToValue(flags_, tail);
}

Node& Node::add(const char* key, bool replace) {
    assert(key && key[0]);
    Node& n = const_cast<Node&>(const_cast<const Node&>(*this)[key]);
    if (&n == &UNDEFINED_VALUE) {
        if (getTag() == Tag::UNDEFINED) { flags_ = Tag::OBJECT; }
        auto* val = new ListNode{Tag::UNDEFINED, nullptr, key};
        ListNode* obj = getNode();
        if (!obj) {
            pval_ = val;
        } else {
            while (obj->next) { obj = obj->next; }
            obj->next = val;
        }
        return val->value;
    } else if (replace && &n != &INVALID_VALUE) {
        n = Node();
    }
    return n;
}

const Node& Node::at(const char* key) const {
    if (getTag() == Tag::UNDEFINED) { return UNDEFINED_VALUE; }
    if (getTag() != Tag::OBJECT) { return INVALID_VALUE; }
    ListNode* obj = pval_;
    while (obj && obj->key != key) {
      obj = obj->next;
    }
    return obj ? obj->value : UNDEFINED_VALUE;
}

const Node& Node::at(int idx) const {
    if (getTag() == Tag::UNDEFINED) { return UNDEFINED_VALUE; }
    if (getTag() != Tag::ARRAY) { return INVALID_VALUE; }
    ListNode* array = getNode();
    do {
        while (array && array->value.getTag() == Tag::YAML_COMMENT) { array = array->next; }
    } while (idx-- && array && (array = array->next));
    return array ? array->value : UNDEFINED_VALUE;
}

Node& Node::operator[](int idx) {
    int n = size();
    if (idx > n) { return INVALID_VALUE; }
    if (idx == n) { return push_back(Node()); }
    return const_cast<Node&>(const_cast<const Node&>(*this)[idx]);
}

bool Node::remove(const char* key) {
    if (getTag() != Tag::OBJECT) { return false; }

    ListNode** obj = &pval_;
    while (*obj && (*obj)->key != key) {
        obj = &(*obj)->next;
    }
    if (!*obj) { return false; }
    delete std::exchange(*obj, (*obj)->next);
    return true;
}

Node& Node::insert(int idx, Node&& val) {
    if (this != &UNDEFINED_VALUE && getTag() == Tag::UNDEFINED) { flags_ = Tag::ARRAY; }
    if (getTag() != Tag::ARRAY) { return INVALID_VALUE; }
    ListNode* item = new ListNode{std::move(val), nullptr, {}};
    ListNode* array = pval_;
    if (!array || idx == 0) { item->next = array; pval_ = item; return item->value; }
    for (int ii = 1; ii < idx && array->next; ++ii) { array = array->next; }
    item->next = array->next;
    array->next = item;
    return item->value;
}

Node& Node::push_back(Node&& val) { return insert(INT_MAX, std::move(val)); }

bool Node::remove(int idx) {
    if (getTag() != Tag::ARRAY || !pval_) { return false; }
    if (idx == 0) {
        delete std::exchange(pval_, pval_->next);
        return true;
    }
    ListNode* obj = pval_;
    while (obj && --idx) { obj = obj->next; }  // note pre-decrement to get node before [idx]
    if (obj && obj->next) {
        delete std::exchange(obj->next, obj->next->next);
        return true;
    }
    return false;
}

void Node::merge(Node&& src) {
    if (src.getTag() != Tag::OBJECT || !src.getNode() || this == &UNDEFINED_VALUE) {
      return; }
    if (getTag() != Tag::UNDEFINED && getTag() != Tag::OBJECT) {
      return; }
    for (auto other : src.items()) {
        Node& ours = add(other->key.getString());
        if (ours.getTag() == Tag::OBJECT && other->value.getTag() == Tag::OBJECT) {
            ours.merge(std::move(other->value));
        }  else {
            ours = std::move(other->value);
        }
    }
}

int Node::size() const {
    int n = 0;
    for (ListNode* obj = getNode(); obj; obj = obj->next) { ++n; }
    return n;
}

template<> double Node::as(double _default, bool* ok) const {
    if (ok) { *ok = true; }
    if (isNumber() || getTag() == Tag::JSON_BOOL) { return fval_; }
    if (getTag() == Tag::STRING && (getFlags() & Tag::YAML_STRINGMASK) == Tag::YAML_UNQUOTED) {
        char* endptr = nullptr;
        auto s = getString();
        double val = _default;
        if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'b' || s[1] == 'o')) {
            val = strtoul(&s[2], &endptr, s[1] == 'x' ? 16 : s[1] == 'b' ? 2 : 8);
        } else if (!s.empty()) {
            val = string2double(s.c_str(), &endptr);
        }
        // endptr should point to '\0' terminator char after successful conversion
        if (endptr && *endptr == '\0') { return val; }
    }
    if (ok) { *ok = false; }
    return _default;
}

template<> std::string Node::as(std::string _default, bool* ok) const {
    if (ok) { *ok = true; }
    if (getTag() == Tag::JSON_BOOL) { return fval_ != 0.0 ? "true" : "false"; }
    if (isNumber()) { return double2string(getNumber()); }
    if (getTag() == Tag::STRING) { return getString(); }
    if (ok) { *ok = false; }
    return _default;
}

template<> bool Node::as(bool _default, bool* ok) const {
    // YAML 1.2 only allows true/false
    static const char* boolstrs[] = {"true","false","True","False","TRUE","FALSE"};
    //"y","n","Y","N","yes","no","Yes","No","YES","NO","on","off","On","Off","ON","OFF"};

    if (ok) { *ok = true; }
    if (isNumber() || getTag() == Tag::JSON_BOOL) { return fval_ != 0; }
    if (getTag() == Tag::STRING && ((getFlags() & Tag::YAML_STRINGMASK) == Tag::YAML_UNQUOTED)) {
        int idx = 0;
        for (const char* s : boolstrs) {
            if (strVal == s) { return idx%2 == 0; }
            ++idx;
        }
    }
    if (ok) { *ok = false; }
    return  _default;
}

// only for yaml-cpp compatibility

bool Node::IsNull() const {
    static const char* nullstrs[] = {"~", "null","Null","NULL"};

    if (getTag() == Tag::STRING && ((getFlags() & Tag::YAML_STRINGMASK) == Tag::YAML_UNQUOTED)) {
        for (const char* s : nullstrs) {
            if (strVal == s) { return true; }
        }
    }
    return false;
}

NodeType Node::Type() const {
    switch(getTag()) {
        case Tag::STRING:
        case Tag::NUMBER: return NodeType::Scalar;
        case Tag::ARRAY: return NodeType::Sequence;
        case Tag::OBJECT: return NodeType::Map;
        default: return NodeType::Undefined;  // Null?
    }
}

void Node::setNoWrite(bool nowrite) {
    //if (value == &UNDEFINED_VALUE || value == &INVALID_VALUE) { return; }
    flags_ = nowrite ? (flags_ | Tag::NO_WRITE) : (flags_ & ~Tag::NO_WRITE);
}

ConstNodeIterator Node::begin() const { return ConstNodeIterator{getNode()}; }
ConstNodeIterator Node::end() const { return ConstNodeIterator{nullptr}; }
NodeIterator Node::begin() { return NodeIterator{getNode()}; }
NodeIterator Node::end() { return NodeIterator{nullptr}; }

// Parser

static inline char unescapedChar(char c) {
    switch(c) {
        case '\\':
        case '"':
        case '/':  return c;
        case 'b':  return '\b';
        case 'f':  return '\f';
        case 'n':  return '\n';
        case 'r':  return '\r';
        case 't':  return '\t';
    }
    return '\0';
}

static inline const char* escapedChar(char c) {
    switch(c) {
        case '\\':  return "\\\\";
        case '"':   return "\\\"";
        //case '/':   return "\\/"; -- can be escaped but doesn't need to be
        case '\b':  return "\\b";
        case '\f':  return "\\f";
        case '\n':  return "\\n";
        case '\r':  return "\\r";
        case '\t':  return "\\t";
    }
    return nullptr;
}

const char* jsonStrError(Error err) {
    static const char* errorMsg[] = {"ok", "bad number", "bad string", "bad identifier", "stack overflow",
        "mismatched bracket", "unexpected character", "unquoted key", "breaking bad",
        "allocation failure", "invalid error code"};
    return errorMsg[std::min(size_t(err), size_t(Error::COUNT))];
}

Node parse(const std::string& s, int flags, ParseResult* resultout) {
    return parse(s.c_str(), s.size(), flags, resultout);
}

Node LoadFile(const std::string& filename) {
    std::stringstream buffer;
    {
        std::ifstream instrm(filename);
        buffer << instrm.rdbuf();
    }
    return Load(buffer.str());
}

Node parse(const char* s, size_t len, int flags, ParseResult* resultout) {
    Node doc;
    ParseResult res = parseTo(s, len, &doc, flags);
    if (resultout) { *resultout = res; }
    if (res.error != Error::OK) {
        const char* ends = s + (len > 0 ? len : strlen(s));
        const char* newl = res.endptr;
        while (newl < ends && *newl && *newl != '\n') { ++newl; }
        GAML_LOG("YAML parse error (line %d): %s at %s\n",
                 res.linenum, jsonStrError(res.error), std::string(res.endptr, newl).c_str());
    }
    return doc;
}

// scanners for parseTo(): on error, s is left at error position

static const char* skipLine(const char* s, const char* ends) {
    while (s < ends && *s != '\r' && *s != '\n') { ++s; }
    return s;
}

static void appendUtf8(std::string& out, int u) {
    if (u < 0x80) {
        out.push_back(u);
    } else if (u < 0x800) {
        out.push_back(0xC0 | (u >> 6));
        out.push_back(0x80 | (u & 0x3F));
    } else {
        out.push_back(0xE0 | (u >> 12));
        out.push_back(0x80 | ((u >> 6) & 0x3F));
        out.push_back(0x80 | (u & 0x3F));
    }
}

// s points after opening quote; on success, s points after closing quote
static Error scanDoubleQuoted(const char*& s, const char* ends, int& linenum, std::string& out) {
    const char* s0 = s;
    for (; s < ends; ++s) {
        if (*s == '\n') {
            ++linenum;
        } else if (*s == '"') {
            out.append(s0, s++);
            return Error::OK;
        } else if (*s == '\\') {
            out.append(s0, s);
            if (++s == ends || (*s == '\r' && ++s == ends)) { return Error::BAD_STRING; }
            if (*s == 'u') {
                if (s + 5 > ends) { return Error::BAD_STRING; }
                int u = 0;
                for (int ii = 0; ii < 4; ++ii) {
                    if (!isxdigit(*++s)) { return Error::BAD_STRING; }
                    u = u * 16 + char2int(*s);
                }
                appendUtf8(out, u);  // TODO: surrogate pair (\uD83D\uDE00) gives invalid UTF-8 (2x 3 bytes)
            } else if (*s == '\n') {  // line continuation: skip line break and leading whitespace
                ++linenum;
                while (s+1 < ends && isblank(s[1])) { ++s; }
            } else if (isblank(*s)) {  // YAML escapes "\ " and "\<TAB>"
                out.push_back(*s);
            } else if (char c = unescapedChar(*s)) {
                out.push_back(c);
            } else {
                return Error::BAD_STRING;
            }
            s0 = s+1;
        }
    }
    return Error::BAD_STRING;  // no closing quote
}

static Error scanSingleQuoted(const char*& s, const char* ends, int& linenum, std::string& out) {
    const char* s0 = s;
    for (; s < ends; ++s) {
        if (*s == '\n') { ++linenum; }
        if (*s == '\'') {
            // only escape sequence allowed in single quoted strings is '' -> '
            out.append(s0, s);
            if (++s == ends || *s != '\'') { return Error::OK; }
            s0 = s;
        }
    }
    return Error::BAD_STRING;
}

// s points after '|' or '>'; content must be indented more than parentindent; on success s and linestart are
//  at first non-space char and start of the line after the block
static Error scanBlock(const char*& s, const char* ends, const char*& linestart, int& linenum,
                       char style, int parentindent, std::string& out) {
    char chomp = s < ends && !isspace(*s) ? *s++ : '\n';
    while (s < ends && isblank(*s)) { ++s; }
    if (s < ends && *s == '#') { s = skipLine(s, ends); }  // comment allowed after header

    int blockindent = INT_MAX;
    linestart = nullptr;
    while (s < ends) {
        if (*s == '\n') {
            if (linestart) { out.push_back('\n'); }  // blank lines
            linestart = ++s;
            ++linenum;
            continue;
        }
        if (isspace(*s) && (!linestart || s - linestart < blockindent)) { ++s; continue; }
        if (!linestart) { return Error::BAD_STRING; }
        if (s >= ends || s - linestart <= parentindent) { break; }

        if (blockindent == INT_MAX) { blockindent = s - linestart; }
        else if (s - linestart < blockindent) { return Error::BAD_STRING; }

        const char* s0 = s;
        s = skipLine(s, ends);
        out.append(s0, s).push_back('\n');
        linestart = nullptr;
    }
    if (style == '>') { out = foldBlock(out); }

    if (out.empty()) {  // handle empty block
    } else if (chomp == '-') {
        out.pop_back();
    } else if (chomp != '+') {
        while (out.back() == '\n') { out.pop_back(); }
        out.push_back('\n');
    }
    return Error::OK;
}

// for PARSE_JSON: convert unquoted scalar to bool, null, or number; error for YAML-only strings
static Error toJson(Node& o) {
    Tag t = o.getFlags() & Tag::YAML_STRINGMASK;
    if (t == Tag::YAML_SINGLEQUOTED || t == Tag::YAML_BLOCKSTRING) { return Error::UNEXPECTED_CHAR; }
    if (t != Tag::YAML_UNQUOTED) { return Error::OK; }
    const std::string& str = o.getString();
    if (str == "true" || str == "false") {
        o = Node(str == "true", Tag::JSON_BOOL | Tag::PARSED);
    } else if (str == "null") {
        o = Node(Tag::JSON_NULL | Tag::PARSED);
    } else {
        char* endnum;
        double val = string2double(o.getCStr(), &endnum);
        if (*endnum != '\0') { return Error::BAD_NUMBER; }
        o = Node(val, Tag::NUMBER | Tag::PARSED);
    }
    return Error::OK;
}

ParseResult parseTo(const char *s, size_t len, Node *valueout, int flags) {
    constexpr size_t PARSE_STACK_SIZE = 32;
    // slot 0: sentinel for top level (no key, indent below any line); pos is number of open collections
    ListNode* tails[PARSE_STACK_SIZE] = {};  // nullptr above pos; comments before first collection go to [1]
    Tag tags[PARSE_STACK_SIZE];
    Node keys[PARSE_STACK_SIZE];
    int indents[PARSE_STACK_SIZE] = {-2};

    Node o(Tag::UNDEFINED);
    int pos = 0;
    // on error, delete collections under construction
    struct Cleanup { ListNode** tails; ~Cleanup() {
        for (size_t ii = 0; ii < PARSE_STACK_SIZE; ++ii) { listToValue(Tag::ARRAY, tails[ii]); }
    } } cleanup{tails};
    int indent = 0;
    int flowlevel = 0;
    int linenum = 1;
    bool separator = true;
    bool docstart = false;  // seen "---"
    char nextchar;
    const char* s0 = s;
    const char* linestart = s;
    const char* endptr = s;
    const char* ends = len > 0 ? s + len : s + strlen(s);

    while (1) {
        while (s < ends && isspace(*s)) {
            if (*s == '\n') {
                if (!flowlevel) { linestart = s+1; }
                ++linenum;
            }
            ++s;
        }
        if (s == ends) {
            if (flowlevel) { return {Error::MISMATCH_BRACKET, linenum, s}; }
            indent = -1;
            linestart = s;  // end of input ends the line (for key w/o value at end)
        } else {
            // doubled so that "- " can add 1 and "key:\n- item" nests under key
            if (linestart) { indent = 2*(s - linestart) + isarrayitem(s, ends); }
            if (*s == '{' || *s == '[') { ++flowlevel; }
        }

        if (o) {
            ++s;  // skip ':'
            nextchar = '{';
        } else if (flowlevel || (s < ends && *s == '#')) {
            endptr = s0 = s;
            nextchar = *s++;
        } else if (linestart && indent == 0 && isdocstart(s, ends)) {
            // "---" before document is skipped; we only support a single document per stream
            if (pos || docstart) { return {Error::UNEXPECTED_CHAR, linenum, s}; }
            docstart = true;
            s += 3;
            while (s < ends && isblank(*s)) { ++s; }
            if (s < ends && *s != '#' && *s != '\r' && *s != '\n')
                return {Error::UNEXPECTED_CHAR, linenum, s};
            s = skipLine(s, ends);
            continue;
        } else if (linestart && indent <= indents[pos] && keys[pos]) {
            // next non-empty, non-comment line after key has same or less indent -> key w/o value
            if (!separator) { return {Error::UNEXPECTED_CHAR, linenum, endptr}; }
            Node nul("~", Tag::STRING | Tag::PARSED);
            tails[pos] = insertAfter(tails[pos], new ListNode{std::move(nul), nullptr, std::move(keys[pos])});
            continue;
        } else if (indent < indents[pos]) {
            if (pos == 1 && s < ends) { return {Error::UNEXPECTED_CHAR, linenum, s}; }
            nextchar = tags[pos] == Tag::ARRAY ? ']' : '}';
        } else if (linestart && isarrayitem(s, ends)) {
            // TODO: empty item ("-" w/o value) is dropped instead of being null ("~") as in YAML
            if (indent == indents[pos]) { ++s; continue; }
            nextchar = '[';
        } else {
            endptr = s0 = s;
            nextchar = s < ends ? *s++ : '\0';  // input may not be '\0' terminated
            if (isflowdelim(nextchar)) { return {Error::UNEXPECTED_CHAR, linenum, s0}; }
            linestart = nullptr;
        }

        switch (nextchar) {
        case '"':
        case '\'': {
            std::string str;
            Error err = nextchar == '"' ? scanDoubleQuoted(s, ends, linenum, str) : scanSingleQuoted(s, ends, linenum, str);
            if (err == Error::OK && s < ends && !isdelim(*s)) { err = Error::BAD_STRING; }
            if (err != Error::OK) { return {err, linenum, s}; }
            o = Node(std::move(str), (nextchar == '"' ? Tag::YAML_DBLQUOTED : Tag::YAML_SINGLEQUOTED) | Tag::PARSED);
            break;
        }
        case '[':
        case '{':
            // flowlevel was already incremented for this bracket, so > 1 means we're inside a flow collection;
            //  in a block object, a nested collection (except a new object) needs key and ':'
            if (!separator && (flowlevel > 1 || (!o && tags[pos] == Tag::OBJECT)))
                return {Error::UNEXPECTED_CHAR, linenum, endptr};
            if (++pos == PARSE_STACK_SIZE)
                return {Error::STACK_OVERFLOW, linenum, endptr};
            tags[pos] = (nextchar == '{' ? Tag::OBJECT : Tag::ARRAY);
            keys[pos] = std::move(o);  // o is empty (moved from) unless starting object
            indents[pos] = indent;
            separator = true;
            continue;
        case ']':
        case '}':
            if (tags[pos] != (nextchar == '}' ? Tag::OBJECT : Tag::ARRAY))
                return {Error::MISMATCH_BRACKET, linenum, endptr};
            if (keys[pos])
                return {Error::UNEXPECTED_CHAR, linenum, endptr};
            if (flowlevel > 0) {
                tags[pos] = tags[pos] | Tag::YAML_FLOW;
                --flowlevel;
            }
            o = listToValue(tags[pos], std::exchange(tails[pos], nullptr));
            --pos;
            separator = true;  // separator before collection was checked at '[' or '{'
            break;
        case ':':
        case ',':
            if (separator || !keys[pos] == (nextchar == ':'))
                return {Error::UNEXPECTED_CHAR, linenum, endptr};
            separator = true;
            continue;
        case '\0':
            break;
        // YAML only below
        case '#':  // comment
            s = skipLine(s, ends);
            if (flags & PARSE_COMMENTS) {  // add as item w/o key to current collection
                ListNode*& tail = tails[std::max(pos, 1)];
                Node comment(std::string(s0+1, s), Tag::YAML_COMMENT | Tag::PARSED);
                tail = insertAfter(tail, new ListNode{std::move(comment)});
            }
            continue;
        case '|':  // literal block scalar
        case '>': {  // folded block scalar
            std::string str;
            Error err = scanBlock(s, ends, linestart, linenum, nextchar, indents[pos]/2, str);
            if (err != Error::OK) { return {err, linenum, s}; }
            o = Node(std::move(str), Tag::YAML_BLOCKSTRING | Tag::PARSED);
            endptr = s;
            break;
        }
        // Unsupported YAML features
        case '?':  // mapping key
        case '&':  // node anchor
        case '*':  // alias
        case '!':  // tag handle
        case '@':  // reserved
        case '`':  // reserved
            return {Error::UNEXPECTED_CHAR, linenum, endptr};
        default:  // unquoted string
            if (flowlevel) {  // flow key or value
                while (s+1 < ends && !isflowdelim(*s) &&
                       !isendscalar(*s, s[1]) && !(*s == ':' && isflowdelim(s[1]))) { ++s; }
            } else {
                while (s+1 < ends && !isendscalar(*s, s[1])) { ++s; }
                if (s+1 == ends && !isendscalar(*s, '\n')) { ++s; }  // last char of single value
            }
            while (isspace(*(s-1))) { --s; }  // trim trailing spaces
            o = Node(std::string(s0, s), Tag::YAML_UNQUOTED | Tag::PARSED);
            break;
        }

        // flow collection items must be separated by ',' (and keys from values by ':')
        if (flowlevel && !separator) { return {Error::UNEXPECTED_CHAR, linenum, endptr}; }
        separator = false;

        // wait until we see "key: " before starting object to handle single values and objects in arrays
        if (!flowlevel && indent > indents[pos] && iskeydelim(s, ends)) { continue; }

        if ((flags & PARSE_JSON) && o.getTag() == Tag::STRING) {
            Error err = toJson(o);
            if (err != Error::OK) { return {err, linenum, endptr}; }
        }

        if (!pos) {
            *valueout = std::move(o);
            return {Error::OK, linenum, s};
        }

        if (tags[pos] == Tag::OBJECT && !keys[pos]) {
            if (o.getTag() != Tag::STRING)
                return {Error::UNQUOTED_KEY, linenum, endptr};
            keys[pos] = std::move(o);  //o.getString().c_str();
            continue;
        }
        tails[pos] = insertAfter(tails[pos], new ListNode{std::move(o), nullptr, std::move(keys[pos])});
    }
}

// Writer

static constexpr int YAML_KEY_STRING_LEVEL = 0x7FFFF;

static void escapeSingleQuoted(std::string& out, const std::string& str) {
    out.push_back('\'');
    for (char c : str) {
        out.push_back(c);
        if (c == '\'') { out.push_back('\''); }
    }
    out.push_back('\'');
}

static void escapeDoubleQuoted(std::string& out, const std::string& str) {
    out.push_back('"');
    for (char c : str) {
        const char* esc = escapedChar(c);
        char buf[8];
        if (!esc && (unsigned char)c < 0x20) { snprintf(buf, 8, "\\u%04x", c); esc = buf; }
        if (esc) { out.append(esc); } else { out.push_back(c); }
    }
    out.push_back('"');
}

static void escapeQuoted(std::string& out, const std::string& s, char quote) {
    quote == '"' ? escapeDoubleQuoted(out, s) : escapeSingleQuoted(out, s);
}

// final '\n' (if any) is left for the separator
static void blockString(std::string& out, const std::string& str, int indent) {
    size_t n = str.size();
    bool nl = str.back() == '\n';
    out.append(nl ? "|\n" : "|-\n");
    for (size_t ii = 0; ii < n - nl; ++ii) {
        if ((ii == 0 || str[ii-1] == '\n') && str[ii] != '\n') { out.append(indent, ' '); }
        out.push_back(str[ii]);
    }
}

// number, bool, or null that unquoted string would be read as, else undefined
static Node typedScalar(const Node& node) {
    bool ok = false;
    double val = node.as<double>(0, &ok);
    if (ok) { return Node(val); }
    bool b = node.as<bool>(false, &ok);
    if (ok) { return Node(b); }
    return Node(node.IsNull() ? Tag::JSON_NULL : Tag::UNDEFINED);
}

static bool skipValue(const Node& val, bool flow) {
    return !val || bool(val.getFlags() & Tag::NO_WRITE) || (flow && val.getTag() == Tag::YAML_COMMENT);
}

int Writer::spacing(int level) {
    return indent > 0 && level > 0 && level < flowLevel ? indent*level : 0;
}

void Writer::convertArray(std::string& out, const Node& obj, int level) {
    size_t start = out.size();
    bool flow = indent < 2 || level >= flowLevel || (obj.getFlags() & Tag::YAML_FLOW) == Tag::YAML_FLOW;
    const char* lead = flow ? "[" : level > 0 ? "\n" : "";
    for (auto item : obj.items()) {
        if (skipValue(item->value, flow)) { continue; }
        out += out.size() > start ? (flow ? ", " : "\n") : lead;
        if (flow) {
            convert(out, item->value, flowLevel);
            continue;
        }
        out.append(spacing(level), ' ');
        if (item->value.getTag() != Tag::YAML_COMMENT) { out.append("-").append(indent-1, ' '); }
        size_t pos = out.size(), end = pos;
        convert(out, item->value, level+1);
        while (end < out.size() && isspace((unsigned char)out[end])) { ++end; }
        out.erase(pos, end - pos);
    }
    if (out.size() == start) { out += "[]"; }
    else if (flow) { out += "]"; }
    else if (level == 0) { out += "\n"; }
}

void Writer::convertHash(std::string& out, const Node& obj, int level) {
    size_t start = out.size();
    if ((obj.getFlags() & Tag::YAML_FLOW) == Tag::YAML_FLOW) { level = flowLevel; }
    bool flow = !indent || level >= flowLevel;
    std::string sep = flow ? ", " : std::string(std::max(1, 1+extraLines - level), '\n');
    const char* lead = flow ? "{ " : level > 0 ? "\n" : "";
    for (auto item : obj.items()) {
        Node& val = item->value;
        if (skipValue(val, flow)) { continue; }
        out += out.size() > start ? sep.c_str() : lead;
        out.append(spacing(level), ' ');
        if (val.getTag() == Tag::YAML_COMMENT) {
            convert(out, val, level+1);
            continue;
        }
        convert(out, item->key, YAML_KEY_STRING_LEVEL);
        out += ": ";
        size_t pos = out.size();
        convert(out, val, level+1);
        if (pos < out.size() && isspace((unsigned char)out[pos])) { out.erase(pos-1, 1); }
    }
    if (out.size() == start) { out += "{}"; }
    else if (flow) { out += " }"; }
    else if (level == 0) { out += "\n"; }
}

std::string Writer::convert(const Node& obj, int level) {
    std::string out;
    convert(out, obj, level);
    return out;
}

void Writer::convert(std::string& out, const Node& obj, int level) {
    switch (obj.getTag()) {
    case Tag::ARRAY:
        return convertArray(out, obj, level);
    case Tag::OBJECT:
        return convertHash(out, obj, level);
    case Tag::STRING:
        if (!indent) {  // JSON; parsed unquoted number, bool, null are written as such, except keys
            bool parsed = bool(obj.getFlags() & Tag::PARSED);
            Node typed = parsed && level != YAML_KEY_STRING_LEVEL ? typedScalar(obj) : Node();
            return typed ? convert(out, typed, level) : escapeDoubleQuoted(out, obj.getString());
        }
        switch(obj.getFlags() & Tag::YAML_STRINGMASK) {
        case Tag::YAML_SINGLEQUOTED:
            return escapeSingleQuoted(out, obj.getString());
        case Tag::YAML_UNQUOTED: {
            const std::string& str = obj.getString();
            const char* special = level < flowLevel ? "#\r\n" : ",:[]{}#\r\n";  // keys use flow set
            // indicator char at start; for values, -?: only if followed by space (strchr matches '\0')
            bool indicator = strchr("!&*-:?{}[],#|>@`\"'%", str[0]) && (level == YAML_KEY_STRING_LEVEL
                    || !strchr("-?:", str[0]) || strchr(" \t", str[1]));
            if (str.empty() || indicator || isspace((unsigned char)str[0])
                    || isspace((unsigned char)str.back()) || str.back() == ':'
                    || str.find(": ") != std::string::npos || str.find_first_of(special) != std::string::npos
                    || !str.compare(0, 3, "---") || !str.compare(0, 3, "...")
                    || (!(obj.getFlags() & Tag::PARSED)
                        && (str[0] == '-' || isdigit(str[0]) || typedScalar(obj)))) {
                return escapeQuoted(out, str, quote);
            }
            out += str;  // actually unquoted!
            return;
        }
        case Tag::YAML_BLOCKSTRING: {
            // block string node could have been moved/copied or flow level could be different from input
            //  file; quote if first line starts w/ space (no indentation indicator in parser) or for |+
            const std::string& str = obj.getString();
            size_t p = str.find_first_not_of('\n');
            if (level < flowLevel && p != std::string::npos && !isspace((unsigned char)str[p])
                    && str.size() - str.find_last_not_of('\n') <= 2)
                return blockString(out, str, spacing(level));
        }
            [[fallthrough]];
        case Tag::YAML_DBLQUOTED:
        default:
            return escapeDoubleQuoted(out, obj.getString());
        }
    case Tag::NUMBER:
    {
        double val = obj.getNumber();
        bool isint = val > -9.2e18 && val < 9.2e18 && int64_t(val) == val;  // cast is UB for NaN, >= 2^63
        // inf, nan (val - val is nan) as null: not valid JSON, and parser doesn't read YAML .inf/.nan
        out += isint ? std::to_string(int64_t(val)) : val - val != 0 ? "null" : double2string(val);
        return;
    }
    case Tag::JSON_NULL:
        out += "null";
        return;
    case Tag::JSON_BOOL:
        out += obj.as<std::string>("false");  //obj.getNumber() != 0 ? "true" : "false";
        return;
    case Tag::YAML_COMMENT:
        if (indent) { out.append("#").append(obj.getString()); }
        return;
    default:
        return;
    }
}

std::string Dump(const Node& node) {
    YAML::Writer writer;
    writer.indent = 4;
    //writer.extraLines = 1;
    return writer.convert(node);
}

}  // namespace YAML

#ifndef GAML_LIB_ONLY

YAML::Node basicTests()
{
  static const char* yaml = R"(# comment
layer1:
  "sub1": 4
  'sub2': 'hello'
  sub3: {a: 5, b: "test"}
  empty_at_end:
empty_layer:
layer2:
    -   item1
    -          # empty array item
    -   "item2"
    -   - nested array
        - second item
    -   objinarray: val1
        empty_map: {}
        key2: val2
        emptyatend:
)";

  static const char* json = R"({
  "json1": {"sub1": 4, "sub2": "hello"},
  "json2": ["item1", "item2"]
})";

  static const char* colonspace = R"END(
    import: imports/urls.yaml
    fonts: { fontA: { url: https://host/font.woff } }
    sources: { sourceA: { url: 'https://host/tiles/{z}/{y}/{x}.mvt' } }
    textures:
        tex1: { url: path/to/texture.png#not-a-comment, something: else }
        tex2: { url: "../up_a_directory.png" }
    styles:
        styleA:
            texture: https://host/font.woff#this-is-not-a-comment  #but this is
            need:spaceto: make-a-key
            shaders:
                uniforms:
                    u_tex1: "/at_root.png"
                    u_tex2: ["path/to/texture.png", tex2]
                    u_tex3: tex3
                    u_bool: true
                    u_float: 0.25
)END";

  static const char* blocks = R"(# comment
pyblock: |+
  def pyfn(x, y, z=10):
    p = x+y
    return p*z

  def pyfn2(r):
    return r*r
jsonblock: |-
  {"raw": "json", "not": "parsed"}
notablock: 5
emptyblock: |
nested:
  block: |
    function fn(x,y) {
      return x+y;
    }
alsonotablock: something
)";

  static const char* crlfblocks = "block1: |\r\n  Line 1\r\n  Line 2\r\n  Line 3\r\nblock2: |-\r\n  Line 4\r\n  \r\n  Line 6\r\n";

  YAML::Node doc = YAML::parse(yaml);

  doc.merge({
    {"layer1", {
      {"sub3", {
          {"c", "merged"}
      }}
    }},
    {"a", { {"b", "this is a.b"} }},
    {"b", 4.6},
    {"z", "true"},
    {"empty", YAML::Map()}
  });

  std::string teststr = "teststr";
  doc.add("more") = {
    { "level1_1", 4 },
    { "level1_2", 1.45435515E-45 },
    { "level2", {
        { "level2_1", teststr },
        { "level2_2", "5.5" },
    }},
  };

  doc["a"]["c"] = YAML::Array({"this is a.c[0]", "this is a.c[1]", "this is a.c[2]"});
  doc["a"]["d"] = YAML::Array({ { {"a", 5}, {"b", "xxx"} }, "this is a.c[0]"});

  doc["a"]["c"].push_back("this is a.c[3]");
  doc["b"] = 5.6;
  doc["cloned"] = doc["more"].clone();
  doc.add("c") = YAML::Node({{"x", "this is c.x"}, {"y", "this is c.y"}, {"z", 4.5}});
  doc["c"]["a"]["b"] = "create nested with # symbol";

  const YAML::Node& nodec = doc["c"];
  nodec["m"]["n"].as<std::string>("const Node doesn't create anything");

  YAML::Node jdoc = YAML::parse(json);
  //doc.add("jdoc") = std::move(*jdoc.value);
  doc.add("jdoc") = std::move(jdoc);

  doc["colonspace"] = YAML::parse(colonspace);

  doc["single_scalar"] = YAML::parse("test_value");
  doc["single_array"] = YAML::parse("- test_item");
  doc["single_obj"] = YAML::parse("test_key:");

  assert(doc["a"]["b"].Scalar() == "this is a.b");
  assert(doc["b"].as<double>() == 5.6);

  assert(doc["b"].as<int>() == 5);
  assert(doc["b"].as<size_t>() == 5);
  assert(doc["b"].as<float>() == 5.6f);

  doc.remove("b");
  assert(doc["b"].as<double>(0) == 0);

  assert(doc["z"].as<bool>(false) == true);

  doc["layer2"][3].insert(0, "first item");
  doc["layer2"][3].remove(1);
  doc["layer2"][3].push_back("fourth item");
  doc["layer2"][3].insert(2, "third item");

  doc["blocks"] = YAML::parse(blocks);

  doc["crlfblocks"] = YAML::parse(crlfblocks);

  YAML::Writer writer;
  writer.indent = 4;
  writer.extraLines = 1;
  std::string out = writer.convert(doc);
  puts(out.c_str());
  fflush(stdout);

  return doc;
}

int main(int argc, char **argv) {

    if (argc < 2) {
        fprintf(stderr, "No input file specified!\n");
        YAML::Node doc = basicTests();
        return -1;
    }

    std::string infile(argv[1]);
    std::ifstream instrm(infile);  //"stylus-osm.yaml"); //argv[1]);
    std::stringstream buffer;
    buffer << instrm.rdbuf();

    //size_t ext = in.find_last_of('.');
    //std::ofstream outstr(infile.substr(0, ext) + );
    bool isJson = infile.substr(infile.size() - 5) == ".json";

    YAML::Node doc = YAML::parse(buffer.str(), isJson ? YAML::PARSE_JSON : 0);

    YAML::Writer writer;
    writer.indent = isJson ? 0 : 4;
    writer.extraLines = 1;
    std::string out = writer.convert(doc);
    puts(out.c_str());
    return 0;
}

#endif
