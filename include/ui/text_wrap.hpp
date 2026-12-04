// text_wrap.hpp - Breaking a run of text into lines that fit a width.
//
// Pulled out of the renderer so it can be tested without a font. The widths
// come from a callable rather than from ImFont, which is the only thing the
// drawing side has that a test does not.
//
// FontStrings never wrapped at all before this: every draw went through one
// AddText at an unbounded width, so a label given a size by its XML or by two
// anchors drew a single line straight out of its own frame.
#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace wowee::ui {

/// A piece of text and whether it carries a colour of its own. The renderer's
/// markup parser produces these; the wrap works on them rather than on the
/// stripped string so a colour run split across two lines keeps its colour on
/// both.
struct WrapRun {
    std::string text;
    bool  hasColor = false;
    float rgba[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    /// The payload of the |H...|h this run sits inside - "item:3299" and the
    /// like - or empty when the run is not part of a link. Carried so a click
    /// has something to name; the display text alone cannot say what was
    /// clicked.
    std::string link;
    /// And the link's own text as it stands in the line (0x006c6ec5): from its |H to
    /// the |h after its words, or from the colour before it to the |r after it where
    /// that follows at once. What a click on it is told, to be put into a chat line.
    std::string linkText;

    /// An inline texture: the file named by a |Tpath:h:w:ox:oy|t escape.
    ///
    /// When this is set the run draws the picture and `text` is empty. Coin
    /// amounts are written this way - GOLD_AMOUNT_TEXTURE is "%d" followed by
    /// one of these - so a run of them is what a price is made of.
    std::string texture;
    /// Height and width, and how far it is moved right and up: the escape's own
    /// numbers, and once sizePicture has been through them what they come to.
    float texHeight = 0.0f;
    float texWidth = 0.0f;
    bool texWidthGiven = false;
    float texX = 0.0f, texY = 0.0f;
    /// The part of the file shown, left/right/top/bottom as fractions -
    /// the escape's last four numbers over its texture size; all of it by
    /// default.
    float uv[4] = {0.0f, 1.0f, 0.0f, 1.0f};
};

/// Whether two runs are the same style, so adjacent pieces can be merged back
/// into one rather than left as a string of one-word runs.
inline bool sameStyle(const WrapRun& a, const WrapRun& b) {
    // Two links are not one run even in the same colour: merging them would
    // leave a single rect covering both, and a click could not say which.
    if (a.link != b.link) return false;
    // A picture is never merged into a neighbouring run: it draws instead of
    // text rather than beside it, so a merge would lose one or the other.
    if (!a.texture.empty() || !b.texture.empty()) return false;
    if (a.hasColor != b.hasColor) return false;
    if (!a.hasColor) return true;
    return std::equal(std::begin(a.rgba), std::end(a.rgba), std::begin(b.rgba));
}

/// What is as wide as it was measured fits: the client measures and breaks with
/// one function over whole pixels (0x006bd900, 0x006bd390 -> 0x006c21a0), the
/// pieces of a line here add up to a fraction more or less than the whole of it.
inline constexpr float kMeasureSlack = 0.5f;

/// Break runs into lines no wider than wrapWidth.
///
/// `measure` answers the width of a string. A wrapWidth of zero means no soft
/// wrapping, which is what an auto-sized label wants - it is as wide as its own
/// text. A newline still breaks the line at any width: |n is WoW's spelling of
/// one, and a label with an explicit break gets one whether or not anything is
/// wrapping.
///
/// Words, not characters, unless a single word is wider than the whole box and
/// nonSpaceWrap says it may be broken. Thirty-six labels in FrameXML ask for
/// that, all of them prose in a narrow column. Without it the text ends at the
/// letter that does not fit (0x006c1d40: no break on the line and flag 0x40
/// off), and `stopped` is set. The spaces after a word do not make it too wide.
///
/// `indent` is SetIndentedWordWrap's: every line after the first is that much
/// narrower (the client's text layout, 0x006bd390/0x006bdb10, takes 15 screen pixels
/// off the width from the second line on - see kIndentedWrapPixels).
template <typename Measure>
std::vector<std::vector<WrapRun>> wrapText(const std::vector<WrapRun>& runs,
                                           float wrapWidth, bool nonSpaceWrap,
                                           Measure measure, float indent = 0.0f,
                                           bool* stopped = nullptr) {
    if (stopped) *stopped = false;
    std::vector<std::vector<WrapRun>> lines;
    lines.emplace_back();
    float x = 0.0f;
    const float firstWidth = wrapWidth > 0.0f ? wrapWidth + kMeasureSlack : wrapWidth;
    // The width the current line may use: the whole of it on the first line,
    // less the indent on every line after.
    auto widthNow = [&] {
        return (lines.size() > 1 && indent > 0.0f && firstWidth > indent) ? firstWidth - indent : firstWidth;
    };
    auto place = [&](const WrapRun& style, const std::string& piece) {
        if (!lines.back().empty() && sameStyle(lines.back().back(), style)) {
            lines.back().back().text += piece;
        } else {
            WrapRun add = style;
            add.text = piece;
            lines.back().push_back(std::move(add));
        }
    };

    // How wide the text is that the next runs glue on to the end of run `ri`:
    // a colour code or a link's edge is no break point (0x006c1d40 steps
    // over the escapes 0x006bd5a0 reads - |c, |r, |H, |h - with no width and
    // breaks only at a space), so "|cff..Schattenschaden|r.(1510" is one word
    // and goes to the next line whole (T370). Up to the next space, newline
    // or picture.
    const auto glueAfter = [&](size_t ri) {
        float glue = 0.0f;
        for (size_t j = ri + 1; j < runs.size(); ++j) {
            const WrapRun& next = runs[j];
            if (!next.texture.empty()) break;
            const size_t cut = next.text.find_first_of(" \n");
            if (cut == std::string::npos) {
                glue += measure(next.text);
                continue;
            }
            if (cut > 0) glue += measure(next.text.substr(0, cut));
            break;
        }
        return glue;
    };

    for (size_t ri = 0; ri < runs.size(); ++ri) {
        const WrapRun& run = runs[ri];
        // A picture is one indivisible piece. It carries no text, so the loop
        // below would skip it entirely and the coin beside a price would be
        // dropped between the parser and the screen.
        if (!run.texture.empty()) {
            // Zero means "as tall as the line", and the line's height is the
            // font's - which the measure callable is the only way to reach
            // from here.
            const float w = run.texWidth > 0.0f    ? run.texWidth
                          : run.texHeight > 0.0f   ? run.texHeight
                                                   : measure("W");
            if (wrapWidth > 0.0f && x > 0.0f && x + w > widthNow()) {
                lines.emplace_back();
                x = 0.0f;
            }
            lines.back().push_back(run);
            x += w;
            continue;
        }
        size_t at = 0;
        while (at < run.text.size()) {
            // A newline breaks the line whatever the width is. |n is WoW's
            // spelling of one and the markup parser turns it into this, so a
            // label with an explicit break gets one even when nothing is
            // wrapping.
            if (run.text[at] == '\n') {
                lines.emplace_back();
                x = 0.0f;
                ++at;
                continue;
            }
            if (wrapWidth <= 0.0f) {
                // No soft wrapping: take everything up to the next hard break.
                const size_t stop = run.text.find('\n', at);
                place(run, run.text.substr(at, stop == std::string::npos
                                                   ? std::string::npos : stop - at));
                at = (stop == std::string::npos) ? run.text.size() : stop;
                continue;
            }
            // A word and the spaces that follow it, so a break falls between
            // words and the trailing space stays with the line above.
            size_t end = run.text.find_first_of(" \n", at);
            if (end == std::string::npos) {
                end = run.text.size();
            } else if (run.text[end] == '\n') {
                // Stop before it; the branch above takes the break itself.
            } else {
                while (end < run.text.size() && run.text[end] == ' ') ++end;
            }
            std::string word = run.text.substr(at, end - at);
            at = end;

            // What has to fit: the word, without the spaces it ends in.
            const auto bare = [&] {
                const size_t last = word.find_last_not_of(' ');
                return last == std::string::npos ? 0.0f
                       : last + 1 == word.size() ? measure(word)
                                                 : measure(word.substr(0, last + 1));
            };
            float w = measure(word);
            float needs = bare();
            // The word goes on in the next run when it reaches this run's end
            // with no space: what it needs to stay whole on the line.
            const float glued = (at == run.text.size() && !word.empty() && word.back() != ' ')
                                    ? glueAfter(ri) : 0.0f;
            if (x > 0.0f && x + needs + glued > widthNow()) {
                lines.emplace_back();
                x = 0.0f;
                // The break stands in for the space that separated them.
                while (!word.empty() && word.front() == ' ') word.erase(0, 1);
                w = measure(word);
                needs = bare();
            }

            if (needs > widthNow() && !nonSpaceWrap) {
                std::string part;
                for (size_t i = 0; i < word.size();) {
                    size_t n = 1;
                    while (i + n < word.size() && (static_cast<unsigned char>(word[i + n]) & 0xC0) == 0x80) ++n;
                    const std::string more = part + word.substr(i, n);
                    if (x + measure(more) > widthNow()) break;
                    part = more;
                    i += n;
                }
                if (!part.empty()) place(run, part);
                if (stopped) *stopped = true;
                return lines;
            }

            if (needs > widthNow() && nonSpaceWrap) {
                // One word wider than the whole box. Broken by character,
                // which is the only thing left and what the attribute asks for.
                std::string part;
                for (char c : word) {
                    if (!part.empty() && x + measure(part + c) > widthNow()) {
                        place(run, part);
                        lines.emplace_back();
                        x = 0.0f;
                        part.clear();
                    }
                    part += c;
                }
                if (!part.empty()) {
                    place(run, part);
                    x += measure(part);
                }
                continue;
            }

            place(run, word);
            x += w;
        }
    }
    return lines;
}

/// How far SetIndentedWordWrap sets in every wrapped line after the first, in
/// screen pixels (0x006be020); 0x006c7b10 sets such a line 15 pixels in from
/// the left when it is justified left, from the right when right, and a
/// centred one not at all.
inline constexpr float kIndentedWrapPixels = 15.0f;

/// How tall so many lines are (0x006bd900): each as tall as the font, and the
/// font's spacing between them.
[[nodiscard]] inline float textHeight(std::size_t lines, float fontHeight, float spacing) {
    return lines == 0 ? 0.0f
                      : static_cast<float>(lines) * fontHeight + static_cast<float>(lines - 1) * spacing;
}

/// How many lines a box shows (0x00483a40, 0x006bd390): those that fit its
/// height, and one at least.
[[nodiscard]] inline int linesThatFit(float height, float fontHeight, float spacing) {
    const float pitch = fontHeight + spacing;
    if (pitch <= 0.0f) return 1;
    return std::max(1, static_cast<int>(std::floor((height + spacing) / pitch + 1e-3f)));
}

/// The text a box shows of one (0x00483a40): all of it where it fits, else as
/// many of its letters as fit with "..." after them, cut between characters
/// (UTF-8). `fits` says of a text whether the box shows it whole; when not even
/// the dots fit they are it. Without dots, what can be drawn of it.
template <typename Fits>
std::string fitText(const std::string& text, Fits&& fits, const std::string& dots = "...") {
    if (text.empty() || fits(text)) return text;
    std::vector<std::size_t> starts;   // of each character
    for (std::size_t i = 0; i < text.size(); ++i)
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) starts.push_back(i);
    // The longest start that fits: less of it never needs more room.
    std::size_t low = 0, high = starts.size();
    while (low + 1 < high) {
        const std::size_t mid = low + (high - low) / 2;
        if (fits(text.substr(0, starts[mid]) + dots)) low = mid;
        else high = mid;
    }
    return text.substr(0, starts[low]) + dots;
}

/// Where a line starts inside its box, measured from the box's left edge.
///
/// Each line of a block justifies on its own: a centred paragraph has every
/// line centred, not every line started where the widest one started. LEFT,
/// anything unrecognised and a null justify all start at the edge. A box of
/// no width is no box - an auto-sized label is as wide as its own text - so
/// there is nothing to justify inside and the line starts at the edge too.
///
/// A message frame's lines go through this as well as a label's. They used to
/// be drawn with no justify at all, so UIErrorsFrame - 512 wide, anchored to
/// the top middle of the screen, justifyH="CENTER" - started every error at
/// its left edge: a long one looked roughly centred and a short one such as
/// "Not enough mana" sat well left of the middle.
inline float justifyOffset(const char* justifyH, float boxWidth, float lineWidth) {
    if (!justifyH || boxWidth <= 0.0f) return 0.0f;
    const std::string_view j(justifyH);
    if (j == "CENTER") return (boxWidth - lineWidth) * 0.5f;
    if (j == "RIGHT")  return boxWidth - lineWidth;
    return 0.0f;
}

/// Lines wrapText makes at the end of a text that 0x006c7b10 does not lay
/// out. A break at the start of a line is a blank line of its own (0x006bd5a0
/// answers 3 for '\n' and the loop counts a line), a line that ends in a
/// break takes the break with it (0x006c1d40 steps past it), and the loop
/// stops when the next line would start at the terminator. So only the line
/// wrapText opens after the text's last '\n' is not there: "A\n" is one line
/// there, "A\n\n" two (A and a blank), "\n" one. ItemTextFrame's
/// "\n"..text.."\n\n" is the text's lines with a blank one above and below
/// (T444; V563's two dropped lines took page 1's scroll range to 0).
inline int trailingBreakLinesDropped(std::string_view text) {
    return !text.empty() && text.back() == '\n' ? 1 : 0;
}

/// The lines a box must have room for to show `text` whole (0x00483a40 ->
/// 0x004bdef0 -> 0x006bd390): wrapText's lines less the one after a final
/// break, which is never laid out - 0x006bd390 answers every byte as shown
/// once the next line would start at the terminator. So 'Krieger\n' fits a
/// box one line high (T637); 'A\n\n' needs two.
[[nodiscard]] inline std::size_t fittedLineCount(std::size_t wrappedLines, std::string_view text) {
    const auto dropped = static_cast<std::size_t>(trailingBreakLinesDropped(text));
    return wrappedLines > dropped ? wrappedLines - dropped : std::min<std::size_t>(wrappedLines, 1);
}

}  // namespace wowee::ui
