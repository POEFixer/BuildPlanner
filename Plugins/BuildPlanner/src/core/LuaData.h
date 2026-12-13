#pragma once
// BuildPlanner - the Lua data reader
// LuaData.h - reads the data subset of Lua that Path of Building (PoE2) writes its passive tree in
// (src/TreeData/<version>/tree.lua; from 1_0 on it ships no tree.json) and writes the same value as
// JSON text, the form of Path of Building's own tree.json, so the tree loader stays JSON-only
// (TreeData.h, "Update tree data"). Pure, no SDK. Nothing here throws.
//
// What is read (and nothing else):
//   chunk   = "return" value, then only whitespace and comments
//   value   = table | "double-quoted string" | number | true | false | nil
//   table   = "{" [ field { ("," | ";") field } [ "," | ";" ] ] "}"
//   field   = "[" (string | integer) "]" "=" value  |  name "=" value  |  value
//   string  = double quotes; escapes \n \t \r \\ \" \' \a \b \f \v and \ddd (a byte, at most 255); no
//             raw control byte but the tab (Path of Building writes none; JSON would make each six bytes);
//             the bytes must be UTF-8
//   number  = ["-"] digits ["." digits*] [("e" | "E") ["+" | "-"] digits], finite; an integer that fits
//             int64 stays an integer
//   comment = "--" to the end of the line, or "--[[" to the next "]]"
// Anything else (code, calls, single quotes, long strings, hex numbers, other escapes) is refused.
//
// To JSON (as Path of Building's tree.json has it): a table whose keys are exactly 1..n becomes a list in
// key order (positional entries count 1, 2, ...), an empty table an empty list, any other table an object
// whose integer keys are written as decimal text. A key written twice keeps its last value; a nil value
// leaves its key out.
//
// The input is untrusted (a download): LuaLimits caps the text, the tokens, the nesting and each string,
// and the parser keeps its own stack (no recursion), so no input can exhaust the thread's stack. The
// defaults sit about four times above Path of Building's real files, which bounds the memory a hostile
// text can take in the overlay process, and keep the JSON form under the tree loader's cap (it is at most
// five times the text: a float such as 9e15 is written out in full; TreeData.h kTreeFileMaxBytes).
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace bp {

enum class LuaProblem : uint8_t {
    None = 0,
    TooLarge,        // the text is longer than LuaLimits::maxBytes
    NotData,         // no "return" at the start, or text after the returned value
    Syntax,          // a character or token the data subset has no place for
    TooDeep,         // tables nested deeper than LuaLimits::maxDepth
    TooManyTokens,   // more than LuaLimits::maxTokens tokens
    BadString,       // unterminated, a raw line break or control byte, an escape the data never uses, not UTF-8, too long
    BadNumber,       // hex, not finite, an integer out of range, digits running into letters
    BadKey           // a [key] that is neither a string nor an integer
};

struct LuaLimits {
    size_t maxBytes = 12u << 20;          // Path of Building's 1_0 tree.lua: 2.8 MB
    size_t maxTokens = 2000000;           // 1_0: 540 thousand
    size_t maxDepth = 32;                 // 1_0: 6
    size_t maxStringBytes = 64u << 10;    // 1_0: 381
};

struct LuaJsonResult {
    LuaProblem problem = LuaProblem::None;
    size_t offset = 0;        // the byte of the input the problem is at
    std::string json;         // the value as JSON text when Ok; "" otherwise
    std::string detail;       // English, names the problem and the byte; "" when Ok
    bool Ok() const { return problem == LuaProblem::None; }
};

LuaJsonResult LuaDataToJson(std::string_view text, const LuaLimits& limits = {});

// "syntax", "too deep", ... (English, for logs and tests).
const char* LuaProblemName(LuaProblem problem);

} // namespace bp
