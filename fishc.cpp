// fishc: the compiler for Fishtail, a tiny Python-inspired hardware language.
// It translates .fish files into SystemVerilog.
//
// Build:  g++ -std=c++17 -O2 -Wall -Wextra -o fishc fishc.cpp
// Usage:  ./fishc input.fish [-o output.sv]      (use "-o -" for stdout)
//         ./fishc run input.fish [more.fish ...] [--testbench file.sv] [--top module] [--keep-sv]
//
// "run" compiles the files, then simulates them with Icarus Verilog (iverilog and vvp).
// It starts at module main() in one of the files. Without a main, it uses a hand-written
// SystemVerilog testbench: NAME_tb.sv next to a single input NAME.fish, or --testbench FILE.sv.
// With a testbench, the top module is the first one named *_tb (or the first), or --top NAME.
// The generated SystemVerilog goes in a temporary directory that is removed afterwards, unless
// --keep-sv is given, which writes NAME.sv next to each NAME.fish.
// The exit code is non-zero if compilation fails or an assert! fails.
//
// A module looks like a function. Blocks are made by indentation only.
//
//   module half_adder(first_bit bit, second_bit bit) -> (sum bit, carry bit)
//       sum = first_bit ^ second_bit      # top level assignment: always-on logic
//       carry = first_bit & second_bit    # new names are created by assigning to them
//
//   module full_adder(first_bit bit, second_bit bit, carry_in bit) -> (sum bit, carry_out bit)
//       first_sum, first_carry = half_adder(first_bit, second_bit)    # a module call
//       sum, second_carry = half_adder(first_sum, carry_in)
//       carry_out = first_carry | second_carry
//
//   module counter(system_clock clock, reset bit) -> (count u8)
//       on system_clock                   # changes only at a rising clock edge
//           if reset
//               count = 0
//           else
//               count = count + 1
//
// The parameters before '->' are inputs. The names after '->' are outputs.
// A header can span several lines inside its parentheses.
//
// Statements inside a module:
//   NAME = expression             top level: continuous logic (creates NAME if it is new)
//   A, B = module_name(x, y)      builds a copy of a module; keyword arguments also work
//   var NAME TYPE                 an internal signal; needed for anything set in 'on' or 'comb'
//   comb                          a block of combinational logic (always_comb)
//   on CLOCK                      a block that runs at each rising clock edge (always_ff)
//   if / elif / else / pass       inside 'comb' and 'on' blocks
//
// The entry point is "module main()". It is not hardware: it is a test that runs in order,
// builds the circuits by calling modules, and drives them over simulated time.
//
//   module main()
//       var system_clock clock           # inside main, a var may be a clock
//       var reset bit
//       count = counter(system_clock, reset)    # a call builds the circuit once
//       reset = 1                        # inside main, assignments happen in order
//       tick!(system_clock)              # one full clock cycle (10 time units)
//       reset = 0
//       for step in [1, 14]              # step is 1, 2, ... 14; also: repeat 14
//           tick!(system_clock)
//           print!("time={time} count={count}")
//           assert!(count == step, "count should be {step}")
//
// Loops: 'for step in [1, 14]' counts 1 to 14. '[' and ']' include an end, '(' and ')' leave it
// out, so [0, 14) is 0 to 13 and (0, 14] is 1 to 14. 'repeat 14' repeats without a variable.
//
// Macros end in '!' and only work inside main. They do not become hardware:
//   print!("text {signal} {signal:b}")    print a line ({name:b} binary, {name:h} hex, {time})
//   wait!(10)                             let 10 time units pass
//   tick!(clock)                          raise and lower a clock once
//   assert!(condition, "message")         count a check and report it when it fails
//   finish!()                             end the simulation (also happens at the end of main)
//
// Types: bit, clock (1 bit), u1..u4096 (unsigned numbers of that many bits).
// Operators, from loosest to tightest binding (the same order as Python):
//   or   and   not   == != < > <= >=   |   ^   &   << >>   + -   *   ~
// Numbers: 42, 0xFF (8 bits), 0b1010 (4 bits), or SystemVerilog style 8'hFF.
// A result is as wide as its widest operand, and a value may be stored in a wider signal.

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

// ---------------------------------------------------------------- errors

struct Error {
    int line;
    std::string msg;
};

[[noreturn]] static void fail(int line, const std::string& msg) { throw Error{line, msg}; }

// ---------------------------------------------------------------- helpers

static std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) a++;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
    return s.substr(a, b - a);
}

static std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream is(s);
    std::string w;
    while (is >> w) out.push_back(w);
    return out;
}

static bool isIdentStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
static bool isIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

static bool isIdent(const std::string& s) {
    if (s.empty() || !isIdentStart(s[0])) return false;
    for (char c : s)
        if (!isIdentChar(c)) return false;
    return true;
}

// Names that would clash with SystemVerilog or with this language.
static bool isReserved(const std::string& s) {
    static const std::set<std::string> r = {
        // Fishtail
        "module", "var", "on", "comb", "pass", "if", "elif", "else", "and", "or", "not", "True",
        "for", "repeat",
        "False",
        // SystemVerilog keywords people tend to pick as names
        "endmodule", "input", "output", "inout", "logic", "reg", "wire", "assign", "always",
        "always_ff", "always_comb", "always_latch", "begin", "end", "case", "endcase", "for",
        "while", "do", "initial", "final", "posedge", "negedge", "int", "integer", "bit", "byte",
        "shortint", "longint", "real", "time", "string", "event", "type", "signed", "unsigned",
        "default", "return", "function", "endfunction", "task", "endtask", "class", "package",
        "import", "export", "parameter", "localparam", "generate", "genvar", "struct", "union",
        "enum", "typedef", "void", "null", "new", "this", "super", "const", "static", "ref",
        "automatic", "unique", "priority", "interface", "program", "property", "sequence", "var"};
    return r.count(s) > 0;
}

static int bitLength(unsigned long long v) {
    int n = 0;
    while (v) {
        n++;
        v >>= 1;
    }
    return n < 1 ? 1 : n;
}

// Split at 'sep' outside any parentheses or brackets.
static std::vector<std::string> splitTop(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    int depth = 0;
    for (char c : s) {
        if (c == '(' || c == '[') depth++;
        else if (c == ')' || c == ']') depth--;
        if (c == sep && depth == 0) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(cur);
    return out;
}

// Index of the ')' matching the '(' at 'open', or npos.
static size_t findClose(const std::string& s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); i++) {
        if (s[i] == '(') depth++;
        else if (s[i] == ')' && --depth == 0) return i;
    }
    return std::string::npos;
}

// Split "target = expr" at the assignment '=' (not ==, !=, <=, >=).
static bool splitAssign(const std::string& t, std::string& lhs, std::string& rhs) {
    for (size_t i = 0; i < t.size(); i++) {
        if (t[i] != '=') continue;
        char prev = i > 0 ? t[i - 1] : ' ';
        char next = i + 1 < t.size() ? t[i + 1] : ' ';
        if (next == '=') {
            i++;
            continue;
        }
        if (prev == '!' || prev == '<' || prev == '>' || prev == '=') continue;
        lhs = trim(t.substr(0, i));
        rhs = trim(t.substr(i + 1));
        return true;
    }
    return false;
}

// Like findClose, but parentheses inside double-quoted strings are ignored.
static size_t findCloseQuoted(const std::string& s, size_t open) {
    int depth = 0;
    bool inString = false;
    for (size_t i = open; i < s.size(); i++) {
        char c = s[i];
        if (inString) {
            if (c == '\\') i++;
            else if (c == '"') inString = false;
        } else if (c == '"') {
            inString = true;
        } else if (c == '(') {
            depth++;
        } else if (c == ')' && --depth == 0) {
            return i;
        }
    }
    return std::string::npos;
}

// Recognises a macro statement such as print!("hi"). Returns false for anything else.
static bool parseMacro(const std::string& text, int line, std::string& name, std::string& args) {
    std::string r = trim(text);
    size_t i = 0;
    while (i < r.size() && isIdentChar(r[i])) i++;
    if (i == 0 || !isIdentStart(r[0]) || i >= r.size() || r[i] != '!') return false;
    size_t j = i + 1;
    while (j < r.size() && std::isspace(static_cast<unsigned char>(r[j]))) j++;
    if (j >= r.size() || r[j] != '(') return false;
    size_t close = findCloseQuoted(r, j);
    if (close == std::string::npos) fail(line, "missing ')'");
    if (close != r.size() - 1) fail(line, "unexpected text after the macro call");
    name = r.substr(0, i);
    args = trim(r.substr(j + 1, close - j - 1));
    return true;
}

// ---------------------------------------------------------------- source tree

struct Line {
    int indent;
    std::string text;
    int no;
};

struct Node {
    std::string text;
    int no;
    std::vector<Node> kids;
};

// Removes a '#' comment, ignoring '#' inside double-quoted strings.
static std::string stripComment(const std::string& raw, int no) {
    bool inString = false;
    for (size_t i = 0; i < raw.size(); i++) {
        char c = raw[i];
        if (inString) {
            if (c == '\\') i++;
            else if (c == '"') inString = false;
        } else if (c == '"') {
            inString = true;
        } else if (c == '#') {
            return raw.substr(0, i);
        }
    }
    if (inString) fail(no, "unterminated string");
    return raw;
}

// Number of '(' minus number of ')' outside double-quoted strings.
static int parenDelta(const std::string& s) {
    int delta = 0;
    bool inString = false;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (inString) {
            if (c == '\\') i++;
            else if (c == '"') inString = false;
        } else if (c == '"') {
            inString = true;
        } else if (c == '(') {
            delta++;
        } else if (c == ')') {
            delta--;
        }
    }
    return delta;
}

// Reads logical lines. A line with an unclosed '(' continues on the next line.
static std::vector<Line> readLines(std::istream& in) {
    std::vector<Line> lines;
    std::string raw, acc;
    int no = 0, accNo = 0, accIndent = 0, depth = 0;
    while (std::getline(in, raw)) {
        no++;
        raw = stripComment(raw, no);
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        if (trim(raw).empty()) continue;
        const bool forLine = depth == 0 && trim(raw).compare(0, 4, "for ") == 0;
        if (depth == 0) {
            int indent = 0;
            while (indent < static_cast<int>(raw.size()) && raw[indent] == ' ') indent++;
            if (indent < static_cast<int>(raw.size()) && raw[indent] == '\t')
                fail(no, "tabs are not allowed, indent with spaces");
            acc = trim(raw);
            accNo = no;
            accIndent = indent;
        } else {
            acc += " " + trim(raw);
        }
        if (!forLine) depth += parenDelta(raw);
        if (depth < 0) fail(no, "unmatched ')'");
        if (depth == 0) lines.push_back({accIndent, acc, accNo});
    }
    if (depth > 0) fail(accNo, "unclosed '('");
    return lines;
}

static std::vector<Node> parseBlock(const std::vector<Line>& L, size_t& i, int indent) {
    std::vector<Node> out;
    while (i < L.size() && L[i].indent >= indent) {
        if (L[i].indent > indent) fail(L[i].no, "unexpected indentation");
        Node n{L[i].text, L[i].no, {}};
        i++;
        if (i < L.size() && L[i].indent > indent) n.kids = parseBlock(L, i, L[i].indent);
        out.push_back(std::move(n));
    }
    return out;
}

// ---------------------------------------------------------------- types and symbols

struct Port {
    std::string name;
    std::string type;  // source type name, e.g. "u8"
    int width;
};

struct ModuleInfo {
    std::vector<Port> params;   // inputs
    std::vector<Port> returns;  // outputs
};

struct Sym {
    std::string kind;  // "in", "out", "var"
    std::string type;
    int width;
};

static int typeWidth(const std::string& t, int line) {
    if (t == "bit" || t == "clock") return 1;
    if (t.size() >= 2 && t[0] == 'u' &&
        std::all_of(t.begin() + 1, t.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
        if (t.size() > 5) fail(line, "bad width in type '" + t + "'");
        int n = std::stoi(t.substr(1));
        if (n < 1 || n > 4096) fail(line, "width must be between 1 and 4096 in '" + t + "'");
        return n;
    }
    fail(line, "unknown type '" + t + "' (use bit, clock, or u1..u4096)");
}

static std::string bitsText(int w) { return std::to_string(w) + (w == 1 ? " bit" : " bits"); }

static std::string svType(int width) {
    return width == 1 ? "logic" : "logic [" + std::to_string(width - 1) + ":0]";
}

static std::string typeNameForWidth(int width) { return width == 1 ? "bit" : "u" + std::to_string(width); }

// ---------------------------------------------------------------- expressions

struct Expr {
    std::string sv;
    int width = 1;
    bool atom = true;        // can be used inside another expression without parentheses
    std::string op;          // outermost operator, when not an atom
    bool flexible = false;   // plain decimal number: takes the width of where it is used
    unsigned long long value = 0;
    bool name = false;       // a signal name or a single-bit select of one
};

enum class TokenType { Number, Word, Op, End };

struct Token {
    TokenType type = TokenType::End;
    std::string text;
    int width = 0;
    unsigned long long value = 0;
    bool flexible = false;
};

static std::vector<Token> lex(const std::string& s, int line) {
    std::vector<Token> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        char c = s[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            i++;
        } else if (std::isdigit(static_cast<unsigned char>(c))) {
            Token t;
            t.type = TokenType::Number;
            size_t start = i;
            if (c == '0' && i + 1 < n && std::strchr("xXbB", s[i + 1])) {
                bool hex = (s[i + 1] == 'x' || s[i + 1] == 'X');
                i += 2;
                std::string digits;
                while (i < n && (std::isxdigit(static_cast<unsigned char>(s[i])) || s[i] == '_')) {
                    if (s[i] != '_') digits += s[i];
                    i++;
                }
                if (digits.empty()) fail(line, "bad number '" + s.substr(start, i - start) + "'");
                if (!hex && digits.find_first_not_of("01") != std::string::npos)
                    fail(line, "bad binary number '" + s.substr(start, i - start) + "'");
                int width = static_cast<int>(digits.size()) * (hex ? 4 : 1);
                if (width > 64) fail(line, "0x and 0b numbers are limited to 64 bits");
                t.width = width;
                t.value = std::stoull(digits, nullptr, hex ? 16 : 2);
                t.text = std::to_string(width) + (hex ? "'h" : "'b") + digits;
            } else {
                std::string num;
                while (i < n && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '_')) {
                    if (s[i] != '_') num += s[i];
                    i++;
                }
                if (i < n && s[i] == '\'') {  // sized number such as 8'hFF
                    if (num.size() > 4) fail(line, "bad width in '" + s.substr(start, i - start + 1) + "'");
                    int width = std::stoi(num);
                    if (width < 1) fail(line, "a sized number needs a width of at least 1");
                    i++;
                    if (i >= n || !std::strchr("bBoOdDhH", s[i]))
                        fail(line, "expected b, o, d or h after ' in '" + s.substr(start, i - start + 1) + "'");
                    i++;
                    size_t d = i;
                    while (i < n && isIdentChar(s[i])) i++;
                    if (i == d) fail(line, "bad number '" + s.substr(start, i - start) + "'");
                    t.width = width;
                    t.text = s.substr(start, i - start);
                } else {
                    if (num.size() > 19) fail(line, "number '" + num + "' is too large");
                    t.value = std::stoull(num);
                    t.width = bitLength(t.value);
                    t.flexible = true;
                    t.text = num;
                }
            }
            if (i < n && isIdentChar(s[i])) fail(line, "bad number near '" + s.substr(start, i - start + 1) + "'");
            out.push_back(t);
        } else if (isIdentStart(c)) {
            size_t start = i;
            while (i < n && isIdentChar(s[i])) i++;
            Token t;
            t.type = TokenType::Word;
            t.text = s.substr(start, i - start);
            out.push_back(t);
        } else {
            std::string two = s.substr(i, 2);
            Token t;
            t.type = TokenType::Op;
            if (two == "&&" || two == "||") fail(line, "use 'and' / 'or' instead of '" + two + "'");
            if (two == "==" || two == "!=" || two == "<=" || two == ">=" || two == "<<" || two == ">>") {
                t.text = two;
                i += 2;
            } else if (c == '=') {
                fail(line, "'=' is assignment; use '==' to compare");
            } else if (c == '!') {
                fail(line, "use 'not' instead of '!'");
            } else if (std::strchr("+-*&|^~<>()[]", c)) {
                t.text = std::string(1, c);
                i++;
            } else {
                fail(line, std::string("unsupported character '") + c + "' in expression");
            }
            out.push_back(t);
        }
    }
    out.push_back(Token{});  // End
    return out;
}

// Parses an expression in Python's operator order and works out its width.
class ExprParser {
public:
    ExprParser(const std::string& s, int line, const std::map<std::string, Sym>& syms,
               const std::map<std::string, ModuleInfo>& modules)
        : toks_(lex(s, line)), line_(line), syms_(syms), modules_(modules) {}

    Expr parse() {
        Expr e = parseOr();
        if (cur().type != TokenType::End) fail(line_, "unexpected '" + cur().text + "'");
        return e;
    }

private:
    std::vector<Token> toks_;
    size_t pos_ = 0;
    int line_;
    const std::map<std::string, Sym>& syms_;
    const std::map<std::string, ModuleInfo>& modules_;

    const Token& cur() const { return toks_[pos_]; }
    bool isOp(const char* s) const { return cur().type == TokenType::Op && cur().text == s; }
    bool isWord(const char* s) const { return cur().type == TokenType::Word && cur().text == s; }

    static std::string wrap(const Expr& e) { return e.atom ? e.sv : "(" + e.sv + ")"; }

    static Expr binary(const Expr& l, const std::string& op, const Expr& r, int width) {
        Expr e;
        std::string left = (l.atom || l.op == op) ? l.sv : "(" + l.sv + ")";
        e.sv = left + " " + op + " " + wrap(r);
        e.width = width;
        e.atom = false;
        e.op = op;
        return e;
    }

    Expr parseOr() {
        Expr l = parseAnd();
        while (isWord("or")) {
            pos_++;
            l = binary(l, "||", parseAnd(), 1);
        }
        return l;
    }

    Expr parseAnd() {
        Expr l = parseNot();
        while (isWord("and")) {
            pos_++;
            l = binary(l, "&&", parseNot(), 1);
        }
        return l;
    }

    Expr parseNot() {
        if (isWord("not")) {
            pos_++;
            Expr o = parseNot();
            Expr e;
            e.sv = "!" + wrap(o);
            return e;
        }
        return parseComparison();
    }

    bool atComparison() const {
        return cur().type == TokenType::Op &&
               (cur().text == "==" || cur().text == "!=" || cur().text == "<" || cur().text == ">" ||
                cur().text == "<=" || cur().text == ">=");
    }

    Expr parseComparison() {
        Expr l = parseBitOr();
        if (atComparison()) {
            std::string op = cur().text;
            pos_++;
            Expr r = parseBitOr();
            if (atComparison()) fail(line_, "chained comparisons are not supported; join them with 'and'");
            return binary(l, op, r, 1);
        }
        return l;
    }

    Expr parseBitOr() {
        Expr l = parseBitXor();
        while (isOp("|")) {
            pos_++;
            Expr r = parseBitXor();
            l = binary(l, "|", r, std::max(l.width, r.width));
        }
        return l;
    }

    Expr parseBitXor() {
        Expr l = parseBitAnd();
        while (isOp("^")) {
            pos_++;
            Expr r = parseBitAnd();
            l = binary(l, "^", r, std::max(l.width, r.width));
        }
        return l;
    }

    Expr parseBitAnd() {
        Expr l = parseShift();
        while (isOp("&")) {
            pos_++;
            Expr r = parseShift();
            l = binary(l, "&", r, std::max(l.width, r.width));
        }
        return l;
    }

    Expr parseShift() {
        Expr l = parseSum();
        while (isOp("<<") || isOp(">>")) {
            std::string op = cur().text;
            pos_++;
            Expr r = parseSum();
            l = binary(l, op, r, l.width);
        }
        return l;
    }

    Expr parseSum() {
        Expr l = parseProduct();
        while (isOp("+") || isOp("-")) {
            std::string op = cur().text;
            pos_++;
            Expr r = parseProduct();
            l = binary(l, op, r, std::max(l.width, r.width));
        }
        return l;
    }

    Expr parseProduct() {
        Expr l = parseUnary();
        while (isOp("*")) {
            pos_++;
            Expr r = parseUnary();
            l = binary(l, "*", r, std::max(l.width, r.width));
        }
        return l;
    }

    Expr parseUnary() {
        if (isOp("~")) {
            pos_++;
            Expr o = parseUnary();
            Expr e;
            e.sv = "~" + wrap(o);
            e.width = o.width;
            return e;
        }
        return parsePrimary();
    }

    Expr parsePrimary() {
        const Token t = cur();
        Expr e;
        if (t.type == TokenType::End) fail(line_, "the expression ends too early");
        if (t.type == TokenType::Number) {
            pos_++;
            e.sv = t.text;
            e.width = t.width;
            e.flexible = t.flexible;
            e.value = t.value;
            return e;
        }
        if (t.type == TokenType::Op) {
            if (t.text != "(") fail(line_, "unexpected '" + t.text + "'");
            pos_++;
            e = parseOr();
            if (!isOp(")")) fail(line_, "missing ')'");
            pos_++;
            if (!e.atom) {
                e.sv = "(" + e.sv + ")";
                e.atom = true;
            }
            e.name = false;
            return e;
        }
        // A word.
        pos_++;
        if (t.text == "True" || t.text == "False") {
            e.sv = t.text == "True" ? "1'b1" : "1'b0";
            return e;
        }
        if (t.text == "and" || t.text == "or" || t.text == "not") fail(line_, "unexpected '" + t.text + "'");
        auto it = syms_.find(t.text);
        if (it == syms_.end()) {
            if (modules_.count(t.text) && isOp("("))
                fail(line_, "a module call must be the whole right-hand side of an assignment");
            fail(line_, "unknown name '" + t.text +
                            "' (declare it with 'var', or assign to it before using it)");
        }
        if (it->second.type == "clock")
            fail(line_, "'" + t.text + "' is a clock; use it only with 'on' or pass it to a module");
        e.sv = t.text;
        e.width = it->second.width;
        e.name = true;
        if (isOp("[")) {
            pos_++;
            if (it->second.width == 1) fail(line_, "'" + t.text + "' is one bit wide and cannot be indexed");
            if (cur().type != TokenType::Number || !cur().flexible)
                fail(line_, "a bit index must be a plain number");
            unsigned long long index = cur().value;
            pos_++;
            if (!isOp("]")) fail(line_, "missing ']'");
            pos_++;
            if (index >= static_cast<unsigned long long>(it->second.width))
                fail(line_, "bit " + std::to_string(index) + " does not exist in '" + t.text + "' (" +
                                std::to_string(it->second.width) + " bits wide)");
            e.sv = t.text + "[" + std::to_string(index) + "]";
            e.width = 1;
        }
        return e;
    }
};

// ---------------------------------------------------------------- compiler

class Compiler {
public:
    bool hasMain() const { return hasMain_; }

    std::string compile(const std::vector<Node>& top, const std::string& srcName) {
        out_ << "// Generated by fishc from " << srcName << ". Do not edit by hand.\n";
        for (const Node& n : top) module(n);
        return out_.str();
    }

private:
    std::ostringstream out_;   // finished output
    std::ostringstream body_;  // body of the module being compiled
    std::ostringstream initial_;  // statements of module main()
    std::ostringstream* cur_ = &body_;  // where emit() writes
    std::map<std::string, ModuleInfo> modules_;
    // Per-module state.
    std::map<std::string, Sym> syms_;
    std::map<std::string, std::string> drivers_;
    std::set<std::string> instances_;
    std::map<std::string, int> callCounts_;
    std::vector<std::string> decls_;
    std::set<std::string> loopVars_;
    std::vector<std::string> mainVars_;
    bool hasMain_ = false;

    void emit(int ind, const std::string& s) { *cur_ << std::string(ind * 4, ' ') << s << "\n"; }

    Expr expr(const std::string& s, int line) {
        if (trim(s).empty()) fail(line, "missing expression");
        return ExprParser(s, line, syms_, modules_).parse();
    }

    // ----- signals

    void addSignal(const std::string& name, const std::string& kind, const std::string& type, int width,
                   bool declare) {
        syms_[name] = {kind, type, width};
        if (declare) decls_.push_back(svType(width) + " " + name + ";");
    }

    static void checkName(const std::string& id, int line) {
        if (!isIdent(id) || isReserved(id)) fail(line, "bad name '" + id + "'");
        if (id.compare(0, 6, "fishc_") == 0) fail(line, "names starting with 'fishc_' are reserved");
    }

    // Check that 'name' may be driven by block 'blk' and record it.
    void claimTarget(const std::string& name, const std::string& blk, int line) {
        if (!isIdent(name)) fail(line, "can only assign to a plain signal name, got '" + name + "'");
        auto it = syms_.find(name);
        if (it == syms_.end())
            fail(line, "unknown name '" + name + "' (declare it with 'var " + name + " TYPE')");
        if (it->second.kind == "in") fail(line, "'" + name + "' is an input and cannot be assigned");
        if (it->second.type == "clock") fail(line, "'" + name + "' is a clock and cannot be assigned");
        auto d = drivers_.find(name);
        if (d != drivers_.end() && d->second != blk)
            fail(line, "'" + name + "' is already driven by " + d->second +
                           "; a signal can only be driven from one place");
        drivers_[name] = blk;
    }

    void checkFit(const std::string& name, const Expr& e, int line) {
        int w = syms_.at(name).width;
        if (e.width <= w) return;
        if (e.flexible)
            fail(line, "the number " + e.sv + " needs " + bitsText(e.width) + " but '" + name + "' is only " +
                           bitsText(w) + " wide");
        fail(line, "this value is " + bitsText(e.width) + " wide but '" + name + "' is only " + bitsText(w) +
                       " wide");
    }

    // ----- statements inside comb / on blocks

    static void needBody(const Node& n) {
        if (n.kids.empty()) fail(n.no, "expected an indented block under '" + n.text + "'");
    }

    static std::string after(const std::string& text, const std::string& kw, int line) {
        std::string r = trim(text.substr(kw.size()));
        if (r.empty()) fail(line, "missing condition after '" + kw + "'");
        return r;
    }

    static bool looksLikeCall(const std::string& rhs, int line, std::string& name, std::string& args) {
        std::string r = trim(rhs);
        size_t i = 0;
        while (i < r.size() && isIdentChar(r[i])) i++;
        if (i == 0 || !isIdentStart(r[0])) return false;
        size_t j = i;
        while (j < r.size() && std::isspace(static_cast<unsigned char>(r[j]))) j++;
        if (j >= r.size() || r[j] != '(') return false;
        std::string word = r.substr(0, i);
        if (word == "and" || word == "or" || word == "not") return false;
        size_t close = findClose(r, j);
        if (close == std::string::npos) fail(line, "missing ')'");
        if (close != r.size() - 1)
            fail(line, "a module call must be the whole right-hand side of an assignment");
        name = word;
        args = r.substr(j + 1, close - j - 1);
        return true;
    }

    enum class Ctx { Comb, Seq, Main };

    // Turns the text of a string literal such as "count = {count}" into a SystemVerilog format
    // string, and collects the values to print.
    std::string formatString(const std::string& text, int line, std::vector<std::string>& args) {
        if (text.size() < 2 || text.front() != '"' || text.back() != '"')
            fail(line, "expected text in double quotes, for example \"count = {count}\"");
        std::string inner = text.substr(1, text.size() - 2);
        std::string out;
        for (size_t i = 0; i < inner.size();) {
            char c = inner[i];
            if (c == '\\') {
                if (i + 1 >= inner.size() || !std::strchr("nt\\\"", inner[i + 1]))
                    fail(line, "unsupported escape in string (use \\n, \\t, \\\\ or \\\")");
                out += c;
                out += inner[i + 1];
                i += 2;
            } else if (c == '"') {
                fail(line, "a quote inside a string must be written \\\"");
            } else if (c == '%') {
                out += "%%";
                i++;
            } else if (c == '{') {
                if (i + 1 < inner.size() && inner[i + 1] == '{') {
                    out += '{';
                    i += 2;
                    continue;
                }
                size_t close = inner.find('}', i);
                if (close == std::string::npos) fail(line, "missing '}' in string (write '{{' for a literal '{')");
                std::string field = trim(inner.substr(i + 1, close - i - 1));
                i = close + 1;
                std::string spec = "d";
                size_t colon = field.find(':');
                if (colon != std::string::npos) {
                    spec = trim(field.substr(colon + 1));
                    field = trim(field.substr(0, colon));
                }
                if (spec != "d" && spec != "b" && spec != "h")
                    fail(line, "unknown format '" + spec + "' (use d, b or h)");
                if (field.empty()) fail(line, "empty {} in string");
                out += "%0" + spec;
                if (field == "time") {
                    args.push_back("$time");
                } else {
                    Expr e = expr(field, line);
                    args.push_back(e.name || e.flexible ? e.sv : std::to_string(e.width) + "'(" + e.sv + ")");
                }
            } else if (c == '}') {
                if (i + 1 < inner.size() && inner[i + 1] == '}') {
                    out += '}';
                    i += 2;
                } else {
                    fail(line, "single '}' in string (write '}}' for a literal '}')");
                }
            } else {
                out += c;
                i++;
            }
        }
        return out;
    }

    static std::string joinArgs(const std::vector<std::string>& args) {
        std::string out;
        for (const std::string& a : args) out += ", " + a;
        return out;
    }

    void emitFinish(int ind) {
        emit(ind, "if (fishc_checks > 0) begin");
        emit(ind + 1, "if (fishc_failures == 0) $display(\"all %0d checks passed\", fishc_checks);");
        emit(ind + 1, "else $fatal(1, \"%0d of %0d checks failed\", fishc_failures, fishc_checks);");
        emit(ind, "end");
        emit(ind, "$finish;");
    }

    void macroCall(const Node& n, const std::string& name, const std::string& args, const std::string& blk,
                   int ind) {
        int line = n.no;
        if (name == "print") {
            if (args.empty()) {
                emit(ind, "$display();");
                return;
            }
            std::vector<std::string> values;
            std::string fmt = formatString(args, line, values);
            emit(ind, "$display(\"" + fmt + "\"" + joinArgs(values) + ");");
        } else if (name == "wait") {
            Expr e = expr(args, line);
            emit(ind, e.flexible ? "#" + e.sv + ";" : "#(" + e.sv + ");");
        } else if (name == "tick") {
            std::string id = trim(args);
            auto it = syms_.find(id);
            if (!isIdent(id) || it == syms_.end() || it->second.type != "clock" || it->second.kind != "var")
                fail(line, "tick!() needs a clock declared in main with 'var NAME clock'");
            auto d = drivers_.find(id);
            if (d != drivers_.end() && d->second != blk)
                fail(line, "'" + id + "' is already driven by " + d->second);
            drivers_[id] = blk;
            emit(ind, id + " = 1;");
            emit(ind, "#5;");
            emit(ind, id + " = 0;");
            emit(ind, "#5;");
        } else if (name == "assert") {
            size_t comma = std::string::npos;
            int depth = 0;
            bool inString = false;
            for (size_t i = 0; i < args.size(); i++) {
                char c = args[i];
                if (inString) {
                    if (c == '\\') i++;
                    else if (c == '"') inString = false;
                } else if (c == '"') {
                    inString = true;
                } else if (c == '(' || c == '[') {
                    depth++;
                } else if (c == ')' || c == ']') {
                    depth--;
                } else if (c == ',' && depth == 0) {
                    comma = i;
                    break;
                }
            }
            std::string cond = trim(args.substr(0, comma));
            std::string msg = comma == std::string::npos ? "" : trim(args.substr(comma + 1));
            Expr e = expr(cond, line);
            std::vector<std::string> values;
            std::string fmt;
            if (msg.empty()) {
                for (char c : cond) {
                    if (c == '\\' || c == '"') fmt += '\\';
                    if (c == '%') fmt += '%';
                    fmt += c;
                }
            } else {
                fmt = formatString(msg, line, values);
            }
            emit(ind, "fishc_checks = fishc_checks + 1;");
            emit(ind, "if (!(" + e.sv + ")) begin");
            emit(ind + 1, "fishc_failures = fishc_failures + 1;");
            emit(ind + 1, "$display(\"FAILED at line " + std::to_string(line) + ": " + fmt + "\"" +
                              joinArgs(values) + ");");
            emit(ind, "end");
        } else if (name == "finish") {
            if (!args.empty()) fail(line, "finish!() takes no arguments");
            emitFinish(ind);
        } else {
            fail(line, "unknown macro '" + name + "!' (available: print!, wait!, tick!, assert!, finish!)");
        }
    }

    // 'repeat COUNT' and 'for NAME in [FIRST, LAST)' inside main.
    void loop(const Node& n, const std::string& kw, const std::string& blk, int ind) {
        needBody(n);
        auto w = words(n.text);
        if (kw == "repeat") {
            if (w.size() != 2) fail(n.no, "expected 'repeat COUNT'");
            Expr e = expr(w[1], n.no);
            if (!e.flexible || e.value > 1000000000ULL) fail(n.no, "'repeat' needs a plain number");
            emit(ind, "repeat (" + e.sv + ") begin");
        } else {
            // for NAME in [FIRST, LAST]   where '(' or ')' leaves out that end
            const std::string usage = "expected 'for NAME in [FIRST, LAST)' with a plain number at each end";
            std::string rest = trim(n.text.substr(3));
            size_t sp = rest.find_first_of(" \t");
            if (sp == std::string::npos) fail(n.no, usage);
            std::string name = rest.substr(0, sp);
            std::string interval = trim(rest.substr(sp));
            if (interval.size() < 3 || interval.compare(0, 2, "in") != 0 ||
                !std::isspace(static_cast<unsigned char>(interval[2])))
                fail(n.no, usage);
            interval = trim(interval.substr(2));
            if (interval.size() < 5 || (interval.front() != '[' && interval.front() != '(') ||
                (interval.back() != ']' && interval.back() != ')'))
                fail(n.no, usage);
            std::vector<std::string> ends = splitTop(interval.substr(1, interval.size() - 2), ',');
            if (ends.size() != 2) fail(n.no, usage);
            Expr lo = expr(ends[0], n.no);
            Expr hi = expr(ends[1], n.no);
            if (!lo.flexible || !hi.flexible || lo.value > 1000000000ULL || hi.value > 1000000000ULL)
                fail(n.no, usage);
            long long first = static_cast<long long>(lo.value) + (interval.front() == '(' ? 1 : 0);
            long long last = static_cast<long long>(hi.value) - (interval.back() == ')' ? 1 : 0);
            if (last < first) fail(n.no, "the interval " + interval + " contains no numbers");
            int width = bitLength(static_cast<unsigned long long>(last) + 1);
            checkName(name, n.no);
            auto it = syms_.find(name);
            if (it == syms_.end()) {
                addSignal(name, "var", typeNameForWidth(width), width, true);
                loopVars_.insert(name);
            } else if (!loopVars_.count(name) || it->second.width < width) {
                fail(n.no, "'" + name + "' is already used; pick another name for the loop variable");
            }
            claimTarget(name, blk, n.no);
            emit(ind, "for (" + name + " = " + std::to_string(first) + "; " + name + " < " +
                          std::to_string(last + 1) + "; " + name + " = " + name + " + 1) begin");
        }
        stmts(n.kids, Ctx::Main, blk, ind + 1);
        emit(ind, "end");
    }

    void stmts(const std::vector<Node>& ns, Ctx ctx, const std::string& blk, int ind) {
        const bool seq = ctx == Ctx::Seq;
        for (size_t i = 0; i < ns.size();) {
            const Node& n = ns[i];
            std::string macro, macroArgs;
            if (parseMacro(n.text, n.no, macro, macroArgs)) {
                if (ctx != Ctx::Main) fail(n.no, "'" + macro + "!' can only be used inside module main()");
                if (!n.kids.empty()) fail(n.no, "unexpected indented block after a macro call");
                macroCall(n, macro, macroArgs, blk, ind);
                i++;
                continue;
            }
            std::string kw = words(n.text)[0];
            if (kw == "if") {
                needBody(n);
                emit(ind, "if (" + expr(after(n.text, "if", n.no), n.no).sv + ") begin");
                stmts(n.kids, ctx, blk, ind + 1);
                i++;
                while (i < ns.size()) {
                    const Node& m = ns[i];
                    auto w = words(m.text);
                    if (w[0] == "elif") {
                        needBody(m);
                        emit(ind, "end else if (" + expr(after(m.text, "elif", m.no), m.no).sv + ") begin");
                        stmts(m.kids, ctx, blk, ind + 1);
                        i++;
                    } else if (w[0] == "else") {
                        if (w.size() != 1) fail(m.no, "'else' takes no condition (use 'elif')");
                        needBody(m);
                        emit(ind, "end else begin");
                        stmts(m.kids, ctx, blk, ind + 1);
                        i++;
                        break;
                    } else {
                        break;
                    }
                }
                emit(ind, "end");
                continue;
            }
            if (kw == "elif" || kw == "else") fail(n.no, "'" + kw + "' without a matching 'if'");
            if (kw == "repeat" || kw == "for") {
                if (ctx != Ctx::Main) fail(n.no, "'" + kw + "' can only be used inside module main()");
                loop(n, kw, blk, ind);
                i++;
                continue;
            }
            if (kw == "pass") {
                i++;
                continue;
            }
            std::string lhs, rhs;
            if (!splitAssign(n.text, lhs, rhs)) fail(n.no, "expected an assignment, if, or pass");
            std::string callName, callArgs;
            if (looksLikeCall(rhs, n.no, callName, callArgs))
                fail(n.no, "module calls are only allowed at the top level of a module");
            if (!n.kids.empty()) fail(n.no, "unexpected indented block after an assignment");
            claimTarget(lhs, blk, n.no);
            Expr e = expr(rhs, n.no);
            checkFit(lhs, e, n.no);
            emit(ind, lhs + (seq ? " <= " : " = ") + e.sv + ";");
            i++;
        }
    }

    // ----- module header

    struct Decl {
        std::string name, type;
    };

    static std::vector<Decl> parseDecls(const std::string& s, int line, const std::string& what) {
        std::vector<Decl> out;
        std::vector<std::string> items = splitTop(s, ',');
        for (size_t i = 0; i < items.size(); i++) {
            std::string item = trim(items[i]);
            if (item.empty()) {
                if (i + 1 == items.size()) continue;  // trailing comma or empty list
                fail(line, "empty entry in the " + what + " list");
            }
            auto w = words(item);
            if (w.size() != 2)
                fail(line, "expected 'NAME TYPE' in the " + what + " list, got '" + item + "'");
            out.push_back({w[0], w[1]});
        }
        return out;
    }

    void module(const Node& m) {
        int line = m.no;
        if (m.text.compare(0, 7, "module ") != 0)
            fail(line, "expected 'module NAME(parameters) -> (returns)' at the top level");
        std::string rest = trim(m.text.substr(7));
        size_t lp = rest.find('(');
        if (lp == std::string::npos)
            fail(line, "expected '(' after the module name; write 'module NAME(parameters) -> (returns)'");
        std::string name = trim(rest.substr(0, lp));
        if (!isIdent(name) || isReserved(name)) fail(line, "bad module name '" + name + "'");
        if (modules_.count(name)) fail(line, "module '" + name + "' is already defined");
        size_t rp = findClose(rest, lp);
        if (rp == std::string::npos) fail(line, "missing ')' in the module header");
        std::string paramText = rest.substr(lp + 1, rp - lp - 1);
        std::string returnText;
        std::string tail = trim(rest.substr(rp + 1));
        if (!tail.empty()) {
            if (tail.compare(0, 2, "->") != 0) fail(line, "expected '->' after the parameters, got '" + tail + "'");
            tail = trim(tail.substr(2));
            if (tail.empty() || tail[0] != '(') fail(line, "expected '(' after '->'");
            size_t rp2 = findClose(tail, 0);
            if (rp2 == std::string::npos) fail(line, "missing ')' in the return list");
            if (rp2 != tail.size() - 1) fail(line, "unexpected text after the return list");
            returnText = tail.substr(1, rp2 - 1);
        }
        const bool isMain = name == "main";

        syms_.clear();
        drivers_.clear();
        instances_.clear();
        callCounts_.clear();
        decls_.clear();
        loopVars_.clear();
        mainVars_.clear();
        body_.str("");
        body_.clear();
        initial_.str("");
        initial_.clear();
        cur_ = &body_;

        ModuleInfo info;
        for (const Decl& d : parseDecls(paramText, line, "parameter")) {
            checkName(d.name, line);
            if (syms_.count(d.name)) fail(line, "'" + d.name + "' is declared twice");
            int w = typeWidth(d.type, line);
            addSignal(d.name, "in", d.type, w, false);
            info.params.push_back({d.name, d.type, w});
        }
        for (const Decl& d : parseDecls(returnText, line, "return")) {
            checkName(d.name, line);
            if (syms_.count(d.name)) fail(line, "'" + d.name + "' is declared twice");
            if (d.type == "clock") fail(line, "a clock must be an input, not a return value");
            int w = typeWidth(d.type, line);
            addSignal(d.name, "out", d.type, w, false);
            info.returns.push_back({d.name, d.type, w});
        }
        if (isMain && (!info.params.empty() || !info.returns.empty()))
            fail(line, "module main() takes no parameters and returns nothing");
        if (m.kids.empty()) fail(line, "expected an indented block under the module header");
        if (isMain) {
            hasMain_ = true;
            decls_.push_back("int fishc_checks = 0;");
            decls_.push_back("int fishc_failures = 0;");
        }

        // Pass 1: 'var' declarations, which may appear anywhere in the body.
        for (const Node& n : m.kids) {
            auto w = words(n.text);
            if (w[0] != "var") continue;
            if (w.size() != 3) fail(n.no, "expected 'var NAME TYPE'");
            if (!n.kids.empty()) fail(n.no, "unexpected indented block after a declaration");
            checkName(w[1], n.no);
            if (syms_.count(w[1])) fail(n.no, "'" + w[1] + "' is declared twice");
            if (w[2] == "clock" && !isMain) fail(n.no, "a clock must be an input");
            addSignal(w[1], "var", w[2], typeWidth(w[2], n.no), true);
            if (isMain) mainVars_.push_back(w[1]);
        }

        // Pass 2: behaviour, in order.
        if (isMain) {
            const std::string mainBlk = "the main block";
            // 2a: calls build the circuits first, wherever they appear.
            std::vector<Node> steps;
            for (const Node& n : m.kids) {
                auto w = words(n.text);
                if (w[0] == "var") continue;
                if (w[0] == "on" || w[0] == "comb")
                    fail(n.no, "'" + w[0] + "' is not allowed in module main(); main is a test, not hardware");
                std::string macro, macroArgs, lhs, rhs, callName, callArgs;
                bool isCall = !parseMacro(n.text, n.no, macro, macroArgs) && splitAssign(n.text, lhs, rhs) &&
                              looksLikeCall(rhs, n.no, callName, callArgs);
                if (isCall) {
                    body_ << "\n";
                    topAssignment(n);
                } else {
                    steps.push_back(n);
                }
            }
            // 2b: everything else runs in order inside one 'initial' block.
            cur_ = &initial_;
            stmts(steps, Ctx::Main, mainBlk, 2);
            cur_ = &body_;
            body_ << "\n";
            emit(1, "initial begin");
            for (const std::string& v : mainVars_) {
                auto d = drivers_.find(v);
                if (d != drivers_.end() && d->second.compare(0, 11, "the call to") == 0) continue;
                emit(2, v + " = 0;");
            }
            body_ << initial_.str();
            if (m.kids.back().text.compare(0, 7, "finish!") != 0) emitFinish(2);
            emit(1, "end");
        } else {
            for (const Node& n : m.kids) {
                auto w = words(n.text);
                const std::string& kw = w[0];
                if (kw == "var") continue;
                std::string macro, macroArgs;
                if (parseMacro(n.text, n.no, macro, macroArgs))
                    fail(n.no, "'" + macro + "!' can only be used inside module main()");
                if (kw == "for" || kw == "repeat")
                    fail(n.no, "'" + kw + "' can only be used inside module main()");
                body_ << "\n";
                if (kw == "on") {
                    if (w.size() != 2) fail(n.no, "expected 'on CLOCK'");
                    auto it = syms_.find(w[1]);
                    if (it == syms_.end()) fail(n.no, "unknown name '" + w[1] + "'");
                    if (it->second.type != "clock") fail(n.no, "'" + w[1] + "' is not a clock");
                    needBody(n);
                    emit(1, "// " + n.text);
                    emit(1, "always_ff @(posedge " + w[1] + ") begin");
                    stmts(n.kids, Ctx::Seq, "the 'on " + w[1] + "' block at line " + std::to_string(n.no), 2);
                    emit(1, "end");
                } else if (kw == "comb") {
                    if (w.size() != 1) fail(n.no, "'comb' takes no arguments");
                    needBody(n);
                    emit(1, "// comb");
                    emit(1, "always_comb begin");
                    stmts(n.kids, Ctx::Comb, "the 'comb' block at line " + std::to_string(n.no), 2);
                    emit(1, "end");
                } else if (kw == "if" || kw == "elif" || kw == "else" || kw == "pass") {
                    fail(n.no, "'" + kw + "' is only allowed inside a 'comb' or 'on' block");
                } else {
                    topAssignment(n);
                }
            }
        }

        // Assemble: header, declarations, body.
        std::vector<std::string> ports;
        for (const Port& p : info.params) ports.push_back("input  " + svType(p.width) + " " + p.name);
        for (const Port& p : info.returns) ports.push_back("output " + svType(p.width) + " " + p.name);
        out_ << "\n";
        if (ports.empty()) {
            out_ << "module " << name << ";\n";
        } else {
            out_ << "module " << name << " (\n";
            for (size_t k = 0; k < ports.size(); k++)
                out_ << "    " << ports[k] << (k + 1 < ports.size() ? "," : "") << "\n";
            out_ << ");\n";
        }
        for (const std::string& d : decls_) out_ << "    " << d << "\n";
        out_ << body_.str();
        out_ << "endmodule\n";

        for (const auto& [id, sym] : syms_)
            if (sym.kind != "in" && !drivers_.count(id) && !id.empty())
                std::cerr << "warning: " << (sym.kind == "out" ? "return value" : "var") << " '" << id
                          << "' in module '" << name << "' is never driven\n";
        modules_[name] = info;
    }

    // ----- top-level assignments and module calls

    void topAssignment(const Node& n) {
        std::string lhs, rhs;
        if (!splitAssign(n.text, lhs, rhs)) fail(n.no, "unknown statement '" + n.text + "'");
        if (!n.kids.empty()) fail(n.no, "unexpected indented block after an assignment");
        std::vector<std::string> targets;
        for (const std::string& t : splitTop(lhs, ',')) {
            std::string name = trim(t);
            if (!isIdent(name)) fail(n.no, "can only assign to a plain signal name, got '" + name + "'");
            targets.push_back(name);
        }
        std::string callName, callArgs;
        if (looksLikeCall(rhs, n.no, callName, callArgs)) {
            call(n, targets, callName, callArgs);
            return;
        }
        if (targets.size() != 1) fail(n.no, "only a module call can give several values");
        const std::string& target = targets[0];
        Expr e = expr(rhs, n.no);
        if (!syms_.count(target)) {  // first assignment creates the signal
            checkName(target, n.no);
            addSignal(target, "var", typeNameForWidth(e.width), e.width, true);
        }
        claimTarget(target, "the assignment at line " + std::to_string(n.no), n.no);
        checkFit(target, e, n.no);
        emit(1, "assign " + target + " = " + e.sv + ";");
    }

    // Turns an argument into the SystemVerilog connected to input 'p'.
    std::string argument(const Port& p, const std::string& text, int line) {
        if (p.type == "clock") {
            std::string id = trim(text);
            auto it = syms_.find(id);
            if (!isIdent(id) || it == syms_.end() || it->second.type != "clock")
                fail(line, "input '" + p.name + "' needs a clock, got '" + id + "'");
            return id;
        }
        Expr e = expr(text, line);
        if (e.flexible) {
            if (e.width > p.width)
                fail(line, "the number " + e.sv + " needs " + bitsText(e.width) + " but '" + p.name +
                               "' is only " + bitsText(p.width) + " wide");
            return std::to_string(p.width) + "'d" + std::to_string(e.value);
        }
        if (e.width > p.width)
            fail(line, "this value is " + bitsText(e.width) + " wide but '" + p.name + "' is only " +
                           bitsText(p.width) + " wide");
        if (e.name && e.width == p.width) return e.sv;
        return std::to_string(p.width) + "'(" + e.sv + ")";
    }

    void call(const Node& n, const std::vector<std::string>& targets, const std::string& callName,
              const std::string& argText) {
        if (callName == "main") fail(n.no, "module main() is the entry point and cannot be called");
        auto mod = modules_.find(callName);
        if (mod == modules_.end())
            fail(n.no, "unknown module '" + callName + "' (modules must be defined before they are used)");
        const ModuleInfo& info = mod->second;
        if (targets.size() != info.returns.size())
            fail(n.no, "'" + callName + "' returns " + std::to_string(info.returns.size()) + " value(s) but " +
                           std::to_string(targets.size()) + " name(s) were given");

        std::map<std::string, std::string> conn;  // port -> SystemVerilog
        size_t next = 0;
        bool sawKeyword = false;
        std::vector<std::string> items = splitTop(argText, ',');
        for (size_t k = 0; k < items.size(); k++) {
            std::string item = trim(items[k]);
            if (item.empty()) {
                if (k + 1 == items.size()) continue;
                fail(n.no, "empty argument");
            }
            std::string key, val;
            const Port* port = nullptr;
            if (splitAssign(item, key, val)) {
                if (!isIdent(key)) fail(n.no, "bad argument name '" + key + "'");
                for (const Port& q : info.params)
                    if (q.name == key) port = &q;
                if (!port) fail(n.no, "module '" + callName + "' has no input '" + key + "'");
                sawKeyword = true;
            } else {
                if (sawKeyword) fail(n.no, "a positional argument cannot follow a keyword argument");
                if (next >= info.params.size()) fail(n.no, "too many arguments for '" + callName + "'");
                port = &info.params[next++];
                val = item;
            }
            if (conn.count(port->name)) fail(n.no, "input '" + port->name + "' is given twice");
            conn[port->name] = argument(*port, val, n.no);
        }
        for (const Port& p : info.params)
            if (!conn.count(p.name)) fail(n.no, "missing argument '" + p.name + "' for '" + callName + "'");

        std::string blk = "the call to '" + callName + "' at line " + std::to_string(n.no);
        std::set<std::string> seen;
        for (size_t k = 0; k < targets.size(); k++) {
            const std::string& t = targets[k];
            const Port& r = info.returns[k];
            if (!seen.insert(t).second) fail(n.no, "'" + t + "' appears twice on the left of '='");
            if (!syms_.count(t)) {
                checkName(t, n.no);
                addSignal(t, "var", r.type, r.width, true);
            } else if (syms_[t].width != r.width) {
                fail(n.no, "'" + t + "' is " + bitsText(syms_[t].width) + " wide but '" + r.name +
                               "' returned by '" + callName + "' is " + bitsText(r.width) + " wide");
            }
            claimTarget(t, blk, n.no);
            conn[r.name] = t;
        }

        int count = ++callCounts_[callName];
        std::string inst = callName + "_" + std::to_string(count);
        while (syms_.count(inst) || instances_.count(inst)) inst = callName + "_" + std::to_string(++count);
        instances_.insert(inst);

        std::vector<std::string> ports;
        for (const Port& p : info.params) ports.push_back(p.name);
        for (const Port& p : info.returns) ports.push_back(p.name);
        emit(1, "// " + n.text);
        emit(1, callName + " " + inst + " (");
        for (size_t k = 0; k < ports.size(); k++)
            emit(2, "." + ports[k] + "(" + conn[ports[k]] + ")" + (k + 1 < ports.size() ? "," : ""));
        emit(1, ");");
    }
};

// ---------------------------------------------------------------- main

static const char* kUsage =
    "usage: fishc input.fish [-o output.sv]\n"
    "       fishc run input.fish [more.fish ...] [--testbench file.sv] [--top module] [--keep-sv]\n"
    "       (run simulates module main(), or a SystemVerilog testbench)\n";

// Compiles one file. Prints any error and returns false on failure.
static bool compileFile(const std::string& inPath, const std::string& outPath, bool* hasMain = nullptr) {
    std::ifstream in(inPath);
    if (!in) {
        std::cerr << "fishc: cannot open " << inPath << "\n";
        return false;
    }
    try {
        std::vector<Line> lines = readLines(in);
        size_t i = 0;
        std::vector<Node> tree = parseBlock(lines, i, 0);
        Compiler compiler;
        std::string sv = compiler.compile(tree, inPath);
        if (hasMain) *hasMain = compiler.hasMain();
        if (outPath == "-") {
            std::cout << sv;
        } else {
            std::ofstream o(outPath);
            if (!o) {
                std::cerr << "fishc: cannot write " << outPath << "\n";
                return false;
            }
            o << sv;
        }
    } catch (const Error& e) {
        std::cerr << inPath << ":" << e.line << ": error: " << e.msg << "\n";
        return false;
    }
    return true;
}

static std::string stem(const std::string& path) {
    size_t dot = path.rfind('.');
    size_t slash = path.rfind('/');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return path;
    return path.substr(0, dot);
}

static bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static std::string shellQuote(const std::string& s) {
    std::string o = "'";
    for (char c : s) {
        if (c == '\'') o += "'\\''";
        else o += c;
    }
    return o + "'";
}

// The first module named *_tb in the text, else the first module.
static std::string findTopModule(const std::string& text) {
    std::string first, bench;
    size_t pos = 0;
    while ((pos = text.find("module", pos)) != std::string::npos) {
        bool startOk = pos == 0 || !isIdentChar(text[pos - 1]);
        size_t i = pos + 6;
        pos = i;
        if (!startOk || i >= text.size() || !std::isspace(static_cast<unsigned char>(text[i]))) continue;
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) i++;
        size_t st = i;
        while (i < text.size() && isIdentChar(text[i])) i++;
        std::string name = text.substr(st, i - st);
        if (name.empty()) continue;
        if (first.empty()) first = name;
        if (bench.empty() && endsWith(name, "_tb")) bench = name;
    }
    return bench.empty() ? first : bench;
}

static int exitCode(int status) {
    if (status == -1) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static int runSubcommand(const std::vector<std::string>& args) {
    std::vector<std::string> sources;
    std::string testbench, top;
    bool keepSv = false;
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
        if (a == "--keep-sv") keepSv = true;
        else if ((a == "--testbench" || a == "-t") && i + 1 < args.size()) testbench = args[++i];
        else if (a == "--top" && i + 1 < args.size()) top = args[++i];
        else if (endsWith(a, ".fish")) sources.push_back(a);
        else {
            std::cerr << "fishc run: unexpected argument '" << a << "'\n" << kUsage;
            return 2;
        }
    }
    if (sources.empty()) {
        std::cerr << kUsage;
        return 2;
    }

    // Everything temporary lives in one directory that is removed on every exit path.
    struct TempDir {
        std::filesystem::path path;
        ~TempDir() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } temp{std::filesystem::temp_directory_path() / ("fishc_" + std::to_string(getpid()))};
    std::filesystem::create_directories(temp.path);

    std::vector<std::string> svFiles;
    int mainCount = 0;
    for (size_t k = 0; k < sources.size(); k++) {
        const std::string& src = sources[k];
        std::string out = keepSv ? stem(src) + ".sv"
                                 : (temp.path / (std::to_string(k) + "_" +
                                                 std::filesystem::path(stem(src)).filename().string() + ".sv"))
                                       .string();
        bool hasMain = false;
        if (!compileFile(src, out, &hasMain)) return 1;
        svFiles.push_back(out);
        if (hasMain) mainCount++;
    }
    if (mainCount > 1) {
        std::cerr << "fishc run: only one of the files may define module main()\n";
        return 1;
    }

    if (testbench.empty() && mainCount == 0) {
        if (sources.size() > 1) {
            std::cerr << "fishc run: no module main() found; add one, or give --testbench FILE.sv\n";
            return 1;
        }
        testbench = stem(sources[0]) + "_tb.sv";
        if (!std::filesystem::exists(testbench)) {
            std::cerr << "fishc run: " << sources[0] << " has no module main() and no testbench "
                      << testbench << " exists\n";
            return 1;
        }
    }
    if (!testbench.empty()) {
        std::ifstream tbIn(testbench);
        if (!tbIn) {
            std::cerr << "fishc run: cannot open " << testbench << "\n";
            return 1;
        }
        std::stringstream tbText;
        tbText << tbIn.rdbuf();
        if (top.empty()) top = findTopModule(tbText.str());
    } else if (top.empty()) {
        top = "main";
    }
    if (!isIdent(top)) {
        std::cerr << "fishc run: cannot find a top module in " << testbench << "; pass --top NAME\n";
        return 1;
    }

    if (std::system("command -v iverilog >/dev/null 2>&1 && command -v vvp >/dev/null 2>&1") != 0) {
        std::cerr << "fishc run: iverilog and vvp are needed (install with: sudo apt install iverilog)\n";
        return 1;
    }

    std::string sim = (temp.path / "simulation").string();
    std::string build = "iverilog -g2012 -s " + shellQuote(top) + " -o " + shellQuote(sim);
    for (const std::string& f : svFiles) build += " " + shellQuote(f);
    if (!testbench.empty()) build += " " + shellQuote(testbench);

    int code = exitCode(std::system(build.c_str()));
    if (code == 0) code = exitCode(std::system(("vvp " + shellQuote(sim)).c_str()));
    return code;
}

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    if (!args.empty() && args[0] == "run") return runSubcommand({args.begin() + 1, args.end()});

    std::string inPath, outPath;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "-o" && i + 1 < args.size()) outPath = args[++i];
        else if (inPath.empty()) inPath = args[i];
        else {
            std::cerr << kUsage;
            return 2;
        }
    }
    if (inPath.empty()) {
        std::cerr << kUsage;
        return 2;
    }
    if (outPath.empty()) outPath = stem(inPath) + ".sv";
    return compileFile(inPath, outPath) ? 0 : 1;
}
