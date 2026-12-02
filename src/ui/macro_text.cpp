#include "ui/macro_text.hpp"

namespace wowee {
namespace ui {
namespace {

/// One line of a macro body, trimmed the way both readers trimmed it.
///
/// Walks by index rather than splitting, because a macro body has no trailing
/// newline and the last line has to be read all the same.
class LineReader {
public:
    explicit LineReader(const std::string& text) : text_(text) {}

    bool next(std::string& out) {
        if (pos_ > text_.size()) return false;
        const size_t nl = text_.find('\n', pos_);
        out = (nl != std::string::npos) ? text_.substr(pos_, nl - pos_)
                                        : text_.substr(pos_);
        // A macro written or edited on Windows carries these, and a command
        // with one on the end matches nothing.
        if (!out.empty() && out.back() == '\r') out.pop_back();
        const size_t start = out.find_first_not_of(" \t");
        if (start != std::string::npos) out = out.substr(start);
        else out.clear();
        if (nl == std::string::npos) {
            pos_ = text_.size() + 1;
        } else {
            pos_ = nl + 1;
        }
        return true;
    }

private:
    const std::string& text_;
    size_t pos_ = 0;
};

/// The two prefixes a macro line may carry and still not be executed.
///
/// 0x00564db0 - the routine that runs a macro, from the bar, from RunMacro,
/// from RunMacroText and from a "MACRO name" binding alike - walks the body
/// line by line and hands over a line only when its first character is
/// neither of these. '#' is the directive line the button reads a tooltip from
/// (see macroShowtooltipArg); '-' the client skips beside it, and nothing the
/// interface or this client writes into a macro body begins that way, so a
/// line that starts with one is simply not something to run. It used to be
/// here: a body line "-hello" said "-hello" in chat, where the real client
/// says nothing at all.
///
/// The same loop ends with StopMacro (runMacroCommands).
bool executedAsMacroLine(const std::string& line) {
    return !line.empty() && line.front() != '#' && line.front() != '-';
}

}  // namespace

// 0x00564db0 cuts the body with 0x0076f1e0 on "\r\n" (0x009f15f0): each run
// of characters between line breaks is one line, a run of breaks gives no
// empty lines, and nothing else is cut off - a line's leading spaces stay,
// so an indented "/cast" goes to the edit box as typed (FrameXML's
// ChatEdit_ParseText then reads it as no command) and an indented "#" or "-"
// line is run.
std::vector<std::string> macroCommandLines(const std::string& macroText) {
    std::vector<std::string> commands;
    size_t pos = 0;
    while (pos < macroText.size()) {
        const size_t start = macroText.find_first_not_of("\r\n", pos);
        if (start == std::string::npos) break;
        const size_t end = macroText.find_first_of("\r\n", start);
        const std::string line = macroText.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (executedAsMacroLine(line)) commands.push_back(line);
        pos = end == std::string::npos ? macroText.size() : end;
    }
    return commands;
}

std::string macroShowtooltipArg(const std::string& macroText) {
    LineReader reader(macroText);
    std::string line;
    while (reader.next(line)) {
        if (line.rfind("#showtooltip", 0) != 0 && line.rfind("#show", 0) != 0) {
            continue;
        }
        const size_t space = line.find(' ');
        if (space != std::string::npos) {
            std::string arg = line.substr(space + 1);
            const size_t first = arg.find_first_not_of(" \t");
            // Both copies this replaces tested only whether the argument was
            // empty, which a run of spaces is not, so "#showtooltip   " came
            // back as "   " and was then looked up as the name of a spell.
            if (first != std::string::npos) {
                arg = arg.substr(first);
                const size_t last = arg.find_last_not_of(" \t");
                if (last != std::string::npos) arg.resize(last + 1);
                if (!arg.empty()) return arg;
            }
        }
        // The directive with nothing usable after it: follow the macro.
        return "__auto__";
    }
    return {};
}

}  // namespace ui
}  // namespace wowee
