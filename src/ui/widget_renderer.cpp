#include <utility>
#include <cstring>
#include "pipeline/tga_image.hpp"
#include "ui/alpha_gradient.hpp"
#include "ui/region_colour.hpp"
#include "ui/tooltip_layout.hpp"
#include "ui/texture_variant.hpp"
#include "ui/interface_file.hpp"
#include "ui/widget_renderer.hpp"
#include "ui/texture_variants.hpp"
#include "ui/font_follow.hpp"
#include "ui/text_markup.hpp"
#include "ui/simple_html.hpp"
#include "ui/link_hit.hpp"
#include "ui/edit_lines.hpp"
#include "ui/text_wrap.hpp"
#include <deque>
#include <set>

#include "ui/widget_tree.hpp"
#include "ui/framexml_takeover.hpp"
#include "ui/touch_press.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/stream_wait.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/imgui_blend.hpp"
#include "rendering/imgui_texture.hpp"
#include "pipeline/blp_loader.hpp"
#include "ui/movie_playback.hpp"
#include "core/app_clock.hpp"
#include "core/env_flag.hpp"
#include "ui/interface_fonts.hpp"
#include "core/logger.hpp"

#include "imgui.h"

#include <algorithm>
#include <chrono>
#include <cfloat>
#include <cstdlib>
#include <cmath>
#include <map>
#include <string>
#include <vector>

namespace wowee {
namespace ui {

namespace {

/// A path that resolved to nothing. Stored rather than retried, so one bad
/// SetTexture in an addon does not read a missing file every frame forever.
constexpr VkDescriptorSet kMissing = VK_NULL_HANDLE;

uint32_t packColor(const float rgba[4], float alpha) {
    auto ch = [](float v) {
        return static_cast<uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    return IM_COL32(ch(rgba[0]), ch(rgba[1]), ch(rgba[2]), ch(rgba[3] * alpha));
}

/// A texture's vertex colour. Desaturate.bls reads the vertex alpha alone, so
/// a desaturated texture takes no tint from SetVertexColor.
uint32_t textureColor(const Widget& w) {
    if (!w.desaturated) return packColor(w.color, w.drawAlpha);
    const float white[4] = {1.0f, 1.0f, 1.0f, w.color[3]};
    return packColor(white, w.drawAlpha);
}


/// The shadow under words of this alpha (region_colour.hpp).
uint32_t shadowColor(const Widget& font, float words, float drawAlpha) {
    const float rgba[4] = {font.shadowColor[0], font.shadowColor[1], font.shadowColor[2],
                           region_colour::shadow(font.shadowColor[3], words)};
    return packColor(rgba, drawAlpha);
}
uint32_t shadowColor(const Widget& w, float words) { return shadowColor(w, words, w.drawAlpha); }

/// WoW's inline markup, split into runs of text that share a colour.
///
using TextRun = wowee::ui::WrapRun;
using wowee::ui::parseMarkup;

/// Whether a focused edit box's caret is showing: it shows and hides once
/// every blink-speed seconds, and a speed of 0 leaves it shown (0x00967670).
/// The widget whose playing Rotation turns this texture: the texture itself
/// or the frame it is drawn in.
const Widget* rotationOwner(const WidgetTree& tree, const Widget& w) {
    if (w.animRadians != 0.0f) return &w;
    if (const Widget* p = w.parent ? tree.get(w.parent) : nullptr; p && p->animRadians != 0.0f) return p;
    return nullptr;
}

bool caretBlinkOn(const Widget& w) {
    // Moved: shown, and the count from nothing (0x00964a90).
    if (w.cursorPos != w.editCaretAt) {
        w.editCaretAt = w.cursorPos;
        w.editCaretClock = 0.0f;
        w.editCaretShown = true;
    }
    // A speed of 0 leaves it as it stands.
    if (!(w.editBlinkSpeed > 0.0f)) return w.editCaretShown;
    w.editCaretClock += ImGui::GetIO().DeltaTime;
    if (w.editBlinkSpeed < w.editCaretClock) {
        w.editCaretShown = !w.editCaretShown;
        w.editCaretClock = 0.0f;
    }
    return w.editCaretShown;
}

/// The same string with every escape taken out, for measuring.
std::string strippedText(const std::string& in) {
    std::string out;
    for (const TextRun& r : parseMarkup(in)) out += r.text;
    return out;
}

} // namespace

void WidgetRenderer::initialize(pipeline::AssetManager* assets,
                                rendering::VkContext* vkCtx) {
    assets_ = assets;
    vkCtx_ = vkCtx;
}

const VkDescriptorSet* WidgetRenderer::cachedTexture(const std::string& path,
                                                     uint8_t variant) const {
    // The suffixed key is only built for additive or desaturated art, which
    // is a handful of frames rather than the whole screen. Everything else
    // looks the path up as it stands and allocates nothing.
    auto it = variant != 0 ? textures_.find(textureKey(path, variant)) : textures_.find(path);
    return (it == textures_.end()) ? nullptr : &it->second;
}

VkDescriptorSet WidgetRenderer::resident(const std::string& path, uint8_t variant) const {
    if (path.empty()) return kMissing;
    const VkDescriptorSet* set = cachedTexture(path, variant);
    return set ? *set : kMissing;
}

std::vector<uint8_t> WidgetRenderer::readTextureFile(const std::string& path,
                                                     std::string& resolvedOut) {
    if (!assets_ || path.empty()) return {};

    std::string resolved = textureFileOf(path);
    auto data = assets_->readFile(resolved);
    // Streaming, under texture()'s NoWait: still on its way, not missing -
    // no other spelling is tried and nothing is remembered.
    if (data.empty() && pipeline::stream_wait::deferredNow()) {
        resolvedOut = resolved;
        return data;
    }
    if (data.empty()) {
        // The interface is WotLK's; the assets are whichever expansion this
        // install carries, and the two do not always agree on a folder. The
        // quest icon is the one that differs here - FrameXML asks for
        // Interface\GossipFrame\AvailableQuestIcon, which is where 3.3.5 keeps
        // it, and this install has Interface\Gossip\. Retried rather than
        // aliased at extraction time, because the extractor preserves the
        // paths its MPQs use and is right to.
        static constexpr struct { const char* from; const char* to; } kFolders[] = {
            {.from = "gossipframe\\", .to = "gossip\\"},
        };
        std::string lower = resolved;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const auto& swap : kFolders) {
            const size_t at = lower.find(swap.from);
            if (at == std::string::npos) continue;
            std::string alt = resolved;
            alt.replace(at, std::strlen(swap.from), swap.to);
            data = assets_->readFile(alt);
            if (!data.empty()) { resolved = alt; break; }
            if (pipeline::stream_wait::deferredNow()) return {};
        }
    }
    if (data.empty()) {
        resolved = textureTgaOf(path);
        data = assets_->readFile(resolved);
    }
    resolvedOut = resolved;
    return data;
}

VkDescriptorSet WidgetRenderer::texture(const std::string& path, uint8_t variant) {
    const std::string key = textureKey(path, variant);
    auto it = textures_.find(key);
    if (it != textures_.end()) return it->second;
    if (!assets_ || !vkCtx_ || path.empty()) return kMissing;

    // On the main thread in play: streaming, a file not here yet is fetched
    // in the background and asked for again next frame (the draw wants every
    // uncached texture it shows), drawn as nothing until then - a buff icon
    // on mounting no longer holds the frame for the server.
    std::string resolved;
    std::vector<uint8_t> data;
    {
        pipeline::stream_wait::NoWait noWait;
        data = readTextureFile(path, resolved);
        if (data.empty() && noWait.deferred()) return kMissing;
    }
    if (data.empty()) {
        LOG_WARNING("Widget texture not found: ", path);
        textures_[key] = kMissing;
        return kMissing;
    }
    auto image = pipeline::loadInterfaceImage(data);
    if (!image.isValid()) {
        LOG_WARNING("Widget texture unreadable: ", resolved);
        textures_[key] = kMissing;
        return kMissing;
    }
    // Desaturate.bls reads the texture's own colour and only the vertex
    // alpha, so the draw passes white for the rest (textureColor).
    if (variant & kVariantDesaturate) prepareDesaturated(image.data);
    if (variant & kVariantAlphaMask) prepareAlphaMask(image.data);
    VkDescriptorSet set = vkCtx_->uploadImGuiTexture(image.data.data(), image.width, image.height,
                                                     (variant & kVariantRepeatAcross) != 0,
                                                     (variant & kVariantRepeatDown) != 0);
    textures_[key] = set;
    return set;
}


bool WidgetRenderer::textureSize(const std::string& path, float& w, float& h) {
    if (path.empty()) return false;
    auto known = textureSizes_.find(path);
    if (known != textureSizes_.end()) {
        if (known->second.first <= 0.0f) return false;   // looked up, no good
        w = known->second.first;
        h = known->second.second;
        return true;
    }
    // Deliberately no vkCtx_ here. Asking how big a picture is does not need a
    // GPU, and tying it to one would mean the headless harness could never
    // check any of this - which is what kept this fix unwritten.
    std::string resolved;
    auto data = readTextureFile(path, resolved);
    if (data.empty()) { textureSizes_[path] = {0.0f, 0.0f}; return false; }
    const auto image = pipeline::loadInterfaceImage(data);
    if (!image.isValid() || image.width == 0 || image.height == 0) {
        textureSizes_[path] = {0.0f, 0.0f};
        return false;
    }
    w = static_cast<float>(image.width);
    h = static_cast<float>(image.height);
    textureSizes_[path] = {w, h};
    return true;
}

/// A texture with nothing else to go on is as big as its own picture.
///
/// WoW sizes a region from its image when neither a <Size> nor a pair of
/// opposing anchors says otherwise, and FrameXML leans on it: the status icon
/// beside the friends list's dropdown carries one LEFT anchor and no size at
/// all, so without this it is a region zero by zero and the player's online
/// status never appears.
///
/// Only the axis that has nothing. A texture given a width by two anchors and
/// left open vertically keeps the width and takes only the height, which is how
/// a stretched border piece is meant to work.
/// One texture, sized from its own image. See sizeArtAndText.
void WidgetRenderer::sizeTextureWidget(Widget* w) {
    if (!assets_) return;
    // Of the picture it has now, whatever it had before.
    if (std::exchange(w->widthFromImage, false)) w->width = 0.0f;
    if (std::exchange(w->heightFromImage, false)) w->height = 0.0f;
    if (w->texturePath.empty()) return;
    // A texture with no anchors at all fills its parent, and that rule is
    // older and stronger than this one. Sizing it from its image instead
    // takes every portrait ring, action button icon and bag slot off the
    // frame it is meant to cover and leaves it at whatever the artist
    // happened to save the file at, centred - which warps the entire
    // interface. Reported from a screenshot within minutes of this pass
    // existing.
    //
    // SetAllPoints needs no such guard: it lays down two opposing corners,
    // so the span test below already sees a size and stands aside.
    if (w->anchors.empty()) return;
    // Button art has its own rule and it is the stronger one: it fills the
    // button on any axis its anchors leave open. Sizing it from its image
    // instead made InterfaceOptionsFrameTab's highlight 32 tall on a 24
    // tall tab, overhanging it by eight. The two rules answer the same
    // question, so only one of them may run.
    if (w->buttonArt != ButtonArt::None) return;
    // Anything it already knows about itself wins. Two opposing anchors
    // are a statement about size just as much as <Size> is, so a piece
    // stretched between two others must not be pulled back to its file's
    // dimensions - that is exactly the scroll bar middle, which would stop
    // stretching and become 31 by 256.
    const bool spanX = anchorsSpanAxis(w->anchors, true);
    const bool spanY = anchorsSpanAxis(w->anchors, false);
    const bool needsW = w->width <= 0.0f && !spanX;
    const bool needsH = w->height <= 0.0f && !spanY;
    if (!needsW && !needsH) return;
    float iw = 0.0f, ih = 0.0f;
    if (!textureSize(w->texturePath, iw, ih)) return;
    if (needsW) w->width = iw;
    if (needsH) w->height = ih;
    w->widthFromImage = needsW;
    w->heightFromImage = needsH;
}

/// One label, sized from its own text. See sizeArtAndText.
void WidgetRenderer::sizeFontStringWidget(Widget* w, ImFont* font) {
    if (w->text.empty()) return;
    // Anchors that span an axis give the size on that axis, and the string
    // does not get a say about it. Asked per axis, the way the texture
    // sizing above asks it - anchorsSpanAxis exists for exactly this and
    // this loop was counting instead.
    //
    // Counting is wrong whenever two anchors pin the same axis, or pin one
    // axis twice and the other not at all. Every options category button
    // is that: OptionsList_DisplayButton does
    // `button.text:SetPoint("LEFT", 8, 2)` on a ButtonText that already
    // carries one, so the label had two anchors, neither of which says how
    // tall it is - and the measure that would have said was skipped. The
    // label kept height 0 and drew nothing.
    //
    // That emptied the category list of every options frame at once:
    // Video, Interface and Audio all list their categories with this
    // button. The entries were there and the buttons were there; the names
    // were invisible, so nothing could be read or clicked, and no setting
    // added to the schema could be reached however correctly it registered.
    // What it was measured as before it was held there is not its size.
    const auto forget = [w] {
        if (w->autoSized) w->width = 0.0f;
        if (!w->heightGiven && (w->autoSized || w->wrapsBetweenAnchors)) w->height = 0.0f;
        w->autoSized = w->wrapsBetweenAnchors = false;
        w->measuredText.clear();
    };
    TextSizing sizing = textSizing(*w);
    if (sizing == TextSizing::Held) {
        if (w->autoSized || w->wrapsBetweenAnchors) forget();
        return;
    }
    if (sizing != TextSizing::BetweenSides && w->wrapsBetweenAnchors) {
        forget();
        sizing = textSizing(*w);
    }
    if (sizing == TextSizing::Box) {
        w->wrapsToWidth = false;
        return;
    }

    // A width with no height is a paragraph, not a request to be measured.
    //
    // `<AbsDimension x="285" y="0"/>` is WoW's way of saying "wrap inside
    // 285 and be as tall as that takes", and it is what every block of
    // prose in the interface declares. Reading the zero height as "size
    // yourself" and measuring the text on one unbounded line replaced the
    // 285 with however wide the sentence happened to be - 424 for a short
    // quest description, far more for a real one - and marked the string
    // auto-sized, which is also what tells the draw below not to wrap it.
    // So it drew one line out through the side of the scroll frame that
    // clips it, and everything anchored beneath it sat on top of the lines
    // that should have pushed it down.
    const bool paragraph = sizing == TextSizing::Paragraph;
    const bool spansX = sizing == TextSizing::BetweenSides;

    // The size the draw will use, not a flat twelve.
    //
    // A label with no fontHeight of its own is drawn at the current font
    // size and was measured at twelve, so wherever those differ the rect
    // came out narrower than the glyphs that go in it and the text ran out
    // of its right edge. The money frame is where it shows: the number is
    // anchored to end exactly where the coin icon begins, so the overspill
    // lands on top of the coin.
    //
    // Same face too - the widget's own, then the interface default -
    // rather than whichever face this measure happened to be handed.
    const float size = interfaceFontSize(w->fontHeight);

    // Already the right size for this text, measured the way it would be
    // measured now. A label that has changed what it says is measured
    // again; one sized by its XML is left alone.
    //
    // The size and the face are part of that question. The interface's own
    // typeface is registered after the first frames have been laid out, and
    // a label measured before that kept a rect built from the fallback font
    // for the rest of the session - its text had not changed, so nothing
    // ever looked again. Every one of them then drew glyphs wider than the
    // box it was given, the backpack's coin amounts among them: that rect
    // is anchored to end exactly where the coin picture begins, so the
    // overspill lands on the coin.
    const Widget::TextLayout layout = textLayout(*w);
    const bool sameMeasurement = w->measuredText == w->text &&
                                 w->measuredLayout == layout &&
                                 w->measuredSize == size &&
                                 w->measuredFace == w->fontFace &&
                                 (w->measuredScale == w->effScale * textScreen().uiScale ||
                                  w->text.find("|T") == std::string::npos);
    // Held by its sides: as wide as they are apart, and as tall as its own lines
    // where it has no height of its own (0x00483fa0): they are broken at a width it
    // was given alone, never at its sides.
    if (spansX) {
        if (sameMeasurement && w->wrapsBetweenAnchors) return;
        if (w->autoSized) forget();
    } else if (paragraph) {
        if (sameMeasurement && w->wrapsToWidth) return;
    } else if (w->autoSized && sameMeasurement) {
        return;
    }

    // The face only once there is something to measure: looking it up
    // normalises the name and searches a map, and this runs over every
    // FontString of the interface each frame - nearly all of them already
    // measured. Ahead of the checks above, it was most of the 2.5 ms the
    // sizing pass took over 28,000 widgets.
    ImFont* runFont = interfaceFaceOrDefault(w->fontFace);
    if (!runFont) runFont = font;
    const auto measureRun = [&](const std::string& piece) {
        return runFont->CalcTextSizeA(size, FLT_MAX, 0.0f, piece.c_str()).x;
    };

    const PictureUnits pictures = pictureUnits(size, w->effScale);

    if (spansX) {
        const int rows = static_cast<int>(
            wrapText(parseMarkup(w->text, pictures), w->wordWrap ? givenWidth(*w) : 0.0f, w->nonSpaceWrap, measureRun,
                     w->indentedWordWrap && linkScale_ > 0.0f ? kIndentedWrapPixels / linkScale_ : 0.0f)
                .size());
        w->wrappedLines = rows > 0 ? rows : 1;
        if (!w->heightGiven) w->height = textHeight(static_cast<size_t>(w->wrappedLines), size, w->lineSpacing);
        w->wrapsBetweenAnchors = true;
        w->measuredText = w->text;
        w->measuredLayout = textLayout(*w);
        w->measuredSize = size;
        w->measuredFace = w->fontFace;
        w->measuredScale = w->effScale * textScreen().uiScale;
        return;
    }

    if (paragraph) {
        // The width stays as declared and the height follows the wrap.
        // autoSized stays false on purpose: it is what the draw reads to
        // decide whether there is a box to wrap inside, and this string is
        // exactly the kind that has one.
        w->wrapsToWidth = true;
        const int rows = static_cast<int>(
            wrapText(parseMarkup(w->text, pictures), w->wordWrap ? w->width : 0.0f, w->nonSpaceWrap,
                     measureRun,
                     w->indentedWordWrap && linkScale_ > 0.0f ? kIndentedWrapPixels / linkScale_ : 0.0f)
                .size());
        w->wrappedLines = rows > 0 ? rows : 1;
        w->height = textHeight(static_cast<size_t>(w->wrappedLines), size, w->lineSpacing);
        w->measuredText = w->text;
        w->measuredLayout = textLayout(*w);
        w->measuredSize = size;
        w->measuredFace = w->fontFace;
        w->measuredScale = w->effScale * textScreen().uiScale;
        return;
    }

    w->width = markupWidth(w->text, pictures, measureRun);
    // As tall as the lines it holds. A label sized by its own text can
    // still be several lines: |n breaks one at any width, and giving it a
    // single line's height put whatever anchors below it over the top of
    // the rest.
    const int rows = static_cast<int>(
        wrapText(parseMarkup(w->text, pictures), 0.0f, false, measureRun).size());
    w->wrappedLines = rows > 0 ? rows : 1;
    if (!w->heightGiven) w->height = textHeight(static_cast<size_t>(w->wrappedLines), size, w->lineSpacing);
    w->autoSized = true;
    w->measuredText = w->text;
    w->measuredLayout = textLayout(*w);
    w->measuredSize = size;
    w->measuredFace = w->fontFace;
    w->measuredScale = w->effScale * textScreen().uiScale;
}

/// One tooltip, sized from its own lines - and the lines placed with it.
///
/// This one writes to widgets other than its own: it anchors and sizes
/// each TextLeft font string the tooltip owns. That is why tooltips are
/// still a pass of their own rather than folded into sizeArtAndText -
/// every tooltip has to have placed its lines before any font string is
/// measured, or a line whose id fell below its tooltip's would be
/// measured against the size it had last frame.
namespace {
/// A tooltip line with its |n breaks made real. FrameXML writes most of its
/// multi-line tooltips that way - the Wintergrasp timer's is three lines in
/// one string - and the markup parser only turns them into newlines as it
/// draws. Counted before that, the lines read as one row and ran out of the
/// bottom of the box. "||" is a literal bar and is left alone.
std::string withRealBreaks(const std::string& text) {
    if (text.find('|') == std::string::npos) return text;
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '|' && i + 1 < text.size()) {
            const char next = text[i + 1];
            if (next == '|') { out += "||"; ++i; continue; }
            if (next == 'n' || next == 'N') { out += '\n'; ++i; continue; }
        }
        out += text[i];
    }
    return out;
}
}  // namespace

namespace {
/// A tooltip line's font height: its font string's, or the tooltip's own.
float tooltipLineSize(WidgetTree& tree, const Widget& tip, size_t i) {
    if (i < tip.tooltipLineAnchors.size() && tip.tooltipLineAnchors[i] != 0)
        if (const Widget* fs = tree.get(tip.tooltipLineAnchors[i]); fs && fs->fontHeight > 0.0f) return fs->fontHeight;
    if (!tip.name.empty())
        if (const Widget* fs = tree.findByName(tip.name + "TextLeft" + std::to_string(i == 0 ? 1 : 2));
            fs && fs->fontHeight > 0.0f)
            return fs->fontHeight;
    return interfaceFontSize(tip.fontHeight);
}
}  // namespace

void WidgetRenderer::sizeTooltipWidget(Widget* w, ImFont* font, WidgetTree& tree) {
    if (w->tooltipLines.empty()) return;
    // Only something that really is a tooltip. The flag is set by whichever
    // widget a tooltip setter was called on, and a stray call sets it on a
    // frame that is not one - which then gets resized to fit lines it never
    // meant to show. The character sheet's model frame was 85x34 for that
    // reason: one line of text plus a tooltip's padding, in place of the
    // 233x215 its XML asks for.
    if (w->objectType != "GameTooltip") return;
    namespace tl = tooltip_layout;
    constexpr float kPad = tl::kPad;
    // A line in its own font: the first is the header's (GameTooltipHeaderText),
    // the rest the text's, as their font strings have them.
    const auto sizeOfLine = [&](size_t i) { return tooltipLineSize(tree, *w, i); };
    // A picture counts toward the width, as it does when the line is drawn.
    // The widest of its lines, where a line breaks: runs are added up only
    // until a newline.
    const auto measure = [&](const std::string& text, float lineSize) {
        float widestLine = 0.0f;
        float total = 0.0f;
        for (const auto& run : parseMarkup(text, pictureUnits(lineSize, w->effScale))) {
            if (!run.texture.empty()) {
                total += run.texWidth;
                continue;
            }
            std::size_t at = 0;
            while (true) {
                const std::size_t brk = run.text.find('\n', at);
                const std::string piece = run.text.substr(
                    at, brk == std::string::npos ? std::string::npos : brk - at);
                total += font->CalcTextSizeA(lineSize, FLT_MAX, 0.0f, piece.c_str()).x;
                if (brk == std::string::npos) break;
                widestLine = std::max(widestLine, total);
                total = 0.0f;
                at = brk + 1;
            }
        }
        return std::max(widestLine, total);
    };
    const float screenUnits = tree.uiScale() > 0.0f ? ImGui::GetIO().DisplaySize.x / tree.uiScale() : 0.0f;
    std::vector<tl::Line> sized;
    for (size_t i = 0; i < w->tooltipLines.size(); ++i) {
        const auto& line = w->tooltipLines[i];
        sized.push_back({.wrap = line.wrap,
                         .leftShown = line.leftVisible(),
                         .rightShown = !line.right.empty() && line.rightVisible(),
                         .left = measure(line.left, sizeOfLine(i)),
                         .right = measure(line.right, sizeOfLine(i)),
                         .texture = line.icon.empty() ? 0.0f : sizeOfLine(i) + tl::kTextureGap * screenUnits});
    }
    const auto rowsAt = [&](size_t i, float width) {
        const float lineSize = sizeOfLine(i);
        return wrapText(parseMarkup(withRealBreaks(w->tooltipLines[i].left), pictureUnits(lineSize, w->effScale)), width,
                        false, [&](const std::string& piece) {
            return font->CalcTextSizeA(lineSize, FLT_MAX, 0.0f, piece.c_str()).x;
        });
    };
    const auto room = tl::widths(sized, w->tooltipMinWidth, w->tooltipMinWidthForced, [&](size_t i, float width) {
        float widest = 0.0f;
        for (const auto& row : rowsAt(i, width)) {
            float total = 0.0f;
            for (const auto& run : row) total += run.texture.empty() ? measure(run.text, sizeOfLine(i)) : run.texWidth;
            widest = std::max(widest, total);
        }
        return widest;
    });
    float down = 0.0f;
    for (size_t i = 0; i < w->tooltipLines.size(); ++i) {
        auto& line = w->tooltipLines[i];
        line.wrapAt = room.wrapAt[i];
        line.size = sizeOfLine(i);
        // At least one row, and as many as it has breaks of its own.
        line.lines = std::max<int>(1, static_cast<int>(rowsAt(i, line.wrapAt).size()));
        if (!line.leftVisible()) continue;
        if (down > 0.0f) down += tl::kGap;
        down += line.size * static_cast<float>(line.lines);
    }
    w->tooltipWrapWidth = room.lines;
    w->width = room.lines + kPad * 2.0f + w->tooltipPadding;
    w->height = down + kPad * 2.0f;
    if (std::getenv("WOWEE_TOOLTIP_DIAG") != nullptr) {
        // The arithmetic, printed rather than reasoned about: the caller was
        // reporting the same height whether this counted three rows or eight,
        // which is not something this line can produce - and that is what
        // showed the early return above was being taken.
        static double saidAt = 0.0;
        const double now = core::appTimeSeconds();
        if (now - saidAt > 0.4) {
            saidAt = now;
            LOG_WARNING("  sizeTooltip '", w->name, "': lines=", w->tooltipLines.size(),
                        " fontHeight=", w->fontHeight, " -> height=", w->height,
                        " width=", w->width, " minW=", w->tooltipMinWidth, ")");
        }
    }

    // Put the per-line regions over the lines they stand for.
    //
    // GameTooltipTextLeft<n> is a real FontString - the template declares
    // the first two and anything past that is made on demand - and
    // FrameXML anchors to them by name: SetTooltipMoney hangs the coin
    // frame off TextLeft<NumLines()>. The text of a line is drawn from
    // tooltipLines here; the font strings hold a copy of it for the
    // interface (mirrorTooltipLines) and are not drawn, so their own sizes
    // do not follow the rows. The template's chain - TextLeft2 at
    // TextLeft1's BOTTOMLEFT less two units - then puts each where the rows
    // are not: the flight cost was drawn across the destination's name for
    // exactly that reason.
    //
    // Their own anchors are replaced rather than their heights corrected,
    // so the boxes agree with the rows actually drawn instead of
    // accumulating the template's inter-line offset a second time.
    if (!w->name.empty()) {
        if (w->tooltipLineAnchors.size() < w->tooltipLines.size())
            w->tooltipLineAnchors.resize(w->tooltipLines.size(), 0);
        float top = kPad;
        for (size_t i = 0; i < w->tooltipLines.size(); ++i) {
            const float rowH = w->tooltipLines[i].size * static_cast<float>(w->tooltipLines[i].lines);
            uint32_t& rid = w->tooltipLineAnchors[i];
            if (rid == 0) {
                const std::string ln = w->name + "TextLeft" + std::to_string(i + 1);
                if (const Widget* found = tree.findByName(ln)) rid = found->id;
            }
            // Its picture, and the text past that.
            const auto& line = w->tooltipLines[i];
            const float past = line.icon.empty() ? 0.0f : line.size + tl::kTextureGap * screenUnits;
            Anchor a;
            a.point = "TOPLEFT";
            a.relativeTo = w->id;
            a.relativePoint = "TOPLEFT";
            a.x = kPad;
            a.y = -top;
            if (line.iconWidget != 0) {
                tree.clearPoints(line.iconWidget);
                tree.addPoint(line.iconWidget, a);
                tree.setWidth(line.iconWidget, line.size);
                tree.setHeight(line.iconWidget, line.size);
            }
            if (rid != 0) {
                a.x = kPad + past;
                tree.clearPoints(rid);
                tree.addPoint(rid, a);
                tree.setWidth(rid, std::max(w->width - kPad * 2.0f - past, 1.0f));
                tree.setHeight(rid, rowH);
            }
            if (w->tooltipLines[i].leftVisible()) top += rowH + tl::kGap;
        }
    }
}

/// Every label and every texture that decides its own size, in one pass.
///
/// These were two passes, each walking all 28018 widgets to act on the few
/// thousand of its own kind. The work per widget is small and the walk is
/// not: a Widget is a large struct, so two scans of the array is twice the
/// memory traffic for the same answers. The two are independent - a label is
/// measured from its own text and a texture from its own image, the kinds are
/// disjoint, and neither writes to any widget but its own - so one scan
/// dispatching on kind gives the same result.
///
/// Tooltips are deliberately not in here; see sizeTooltipWidget.
///
/// And only the widgets that changed. One scan was still 2.3ms a frame, over
/// 28,215 widgets of which nearly every one had been measured already and
/// answered "same text, same face, same size" - a cache miss apiece to learn
/// nothing. A measurement reads only the widget's own fields plus a few
/// things every widget shares, so the tree marks a widget whenever one of its
/// fields changes (WidgetTree::markMeasureDirty), and everything is marked
/// whenever one of the shared things does. Measuring a widget that did not
/// need it changes nothing, so marking too much is only ever slower.
void WidgetRenderer::sizeArtAndText(WidgetTree& tree) {
    ImFont* font = interfaceFace("frizqt__");
    if (!font) font = ImGui::GetFont();

    // What the measurements depend on beyond the widget itself. The
    // interface's own typeface is registered after the first frames have been
    // laid out, a label with no height of its own takes the current font
    // size, and a texture cannot be sized until there are assets to read it
    // from - any of those moving means every earlier answer may be wrong.
    const SizingInputs inputs{
        .tree = &tree,
        .assets = assets_,
        .defaultFace = font,
        .currentFont = ImGui::GetCurrentContext() ? ImGui::GetFont() : nullptr,
        .currentFontSize = ImGui::GetCurrentContext() ? ImGui::GetFontSize() : 0.0f,
        .uiScale = tree.uiScale(),
        .faceGeneration = interfaceFaceGeneration(),
    };
    if (!(inputs == sizingInputs_)) {
        sizingInputs_ = inputs;
        tree.markAllMeasureDirty();
    }

    const auto measure = [&](Widget* w) {
        if (font && w->kind == WidgetKind::FontString) sizeFontStringWidget(w, font);
        else if (w->kind == WidgetKind::Texture) sizeTextureWidget(w);
        else if (w->isSimpleHtml) sizeSimpleHtmlWidget(tree, w);
    };
    for (uint32_t id = tree.takeMeasureDirty(1); id != 0;
         id = tree.takeMeasureDirty(id + 1)) {
        Widget* w = tree.get(id);
        if (!w) continue;
        // No face to measure with is not a measurement; keep it for when
        // there is one. The scan used to retry it every frame the same way.
        if (!font && w->kind == WidgetKind::FontString) {
            measureDeferred_.push_back(id);
            continue;
        }
        measure(w);
    }
    for (uint32_t id : measureDeferred_) tree.markMeasureDirty(id);
    measureDeferred_.clear();

    // A slow sweep under the marks, as a net. Every field a measurement reads
    // is written in a handful of places that mark the widget, but a new
    // binding that writes one directly and forgets to would leave a label at a
    // stale size for good. This re-measures a slice of the tree each frame,
    // all of it every second or so at the frame rates this runs at, so such a
    // miss costs a moment of a wrong size rather than the session. 512 of
    // 28,000 widgets is about 2% of what the full scan cost.
    constexpr uint32_t kSweepPerFrame = 512;
    const uint32_t count = static_cast<uint32_t>(tree.size());
    for (uint32_t n = 0; n < kSweepPerFrame && count > 1; ++n) {
        if (sizingSweepAt_ == 0 || sizingSweepAt_ >= count) sizingSweepAt_ = 1;
        if (Widget* w = tree.get(sizingSweepAt_)) measure(w);
        ++sizingSweepAt_;
    }
}



float WidgetRenderer::drawMarkupText(ImDrawList* dl, ImFont* font, float size, float frameScale,
                                     ImVec2 at, uint32_t fallback, float alpha,
                                     const std::string& text, float wrapWidth,
                                     bool nonSpaceWrap, const char* justifyH,
                                     bool forceColor, WidgetTree* linkSink,
                                     uint32_t linkOwner, float indent, float spacing) {
    gradientGlyph_ = 0;
    const auto lines = wrapText(parseMarkup(text, pictureUnits(size, frameScale)), wrapWidth, nonSpaceWrap,
                                [&](const std::string& piece) {
                                    return font->CalcTextSizeA(size, FLT_MAX, 0.0f,
                                                               piece.c_str()).x;
                                }, indent);
    // An indented line's offset (0x006c7b10): in from the left for LEFT, in
    // from the right for RIGHT, none for a centred one.
    const bool justRight = justifyH && std::strcmp(justifyH, "RIGHT") == 0;
    const bool justCenter = justifyH && std::strcmp(justifyH, "CENTER") == 0;
    bool firstLine = true;
    // A picture contributes its own width, not its (empty) text's, or a
    // centred line of coins would be justified as if it were blank.
    const auto runWidth = [&](const TextRun& run) {
        if (!run.texture.empty()) return run.texWidth;
        return font->CalcTextSizeA(size, FLT_MAX, 0.0f, run.text.c_str()).x;
    };
    const auto widthOf = [&](const std::vector<TextRun>& line) {
        float wide = 0.0f;
        for (const TextRun& run : line) wide += runWidth(run);
        return wide;
    };
    // What breaks its lines itself is as wide as the widest of them.
    float boxWidth = wrapWidth;
    if (wrapWidth <= 0.0f && lines.size() > 1)
        for (const auto& line : lines) boxWidth = std::max(boxWidth, widthOf(line));
    // 0x006c7b10: each line lower by the font's height and its spacing.
    const float lineH = size + spacing;
    float y = at.y;
    for (const auto& line : lines) {
        const float lineW = widthOf(line);
        // Each line justifies inside the box on its own, which is what makes a
        // centred paragraph look centred rather than ragged from one offset.
        float x = at.x + justifyOffset(justifyH, boxWidth, lineW);
        if (!firstLine && indent > 0.0f && !justCenter) x += justRight ? -indent : indent;
        firstLine = false;
        for (const TextRun& run : line) {
            if (!run.texture.empty()) {
                const float w = run.texWidth;
                const float h = run.texHeight;
                // Only on the pass that draws the text. The shadow and outline
                // passes repeat the same runs offset by a pixel, and an icon
                // drawn three times reads as a smear rather than as depth.
                if (!forceColor && dl) {
                    VkDescriptorSet tex = resident(run.texture);
                    if (tex != kMissing) {
                        // Sat on the baseline like a capital, which is where
                        // the interface's own money frames put a coin.
                        const float top = y + (size - h) * 0.5f - run.texY;
                        const float left = x + run.texX;
                        dl->AddImage(reinterpret_cast<ImTextureID>(tex),
                                     ImVec2(left, top), ImVec2(left + w, top + h),
                                     ImVec2(run.uv[0], run.uv[2]), ImVec2(run.uv[1], run.uv[3]),
                                     IM_COL32(255, 255, 255,
                                              static_cast<int>(alpha * 255.0f)));
                    }
                }
                x += w;
                continue;
            }
            uint32_t col = fallback;
            // The shadow and outline passes draw the same glyphs in one colour;
            // a run's own colour would light them up.
            if (run.hasColor && !forceColor) {
                float rgba[4] = {run.rgba[0], run.rgba[1], run.rgba[2], run.rgba[3]};
                col = packColor(rgba, alpha);
            }
            const float runW = font->CalcTextSizeA(size, FLT_MAX, 0.0f,
                                                   run.text.c_str()).x;
            if (!dl) {
                // Measured only (drawSimpleHtml's measuring pass).
            } else if (gradientStart_ < 0) {
                dl->AddText(font, size, ImVec2(x, y), col, run.text.c_str());
            } else {
                // Glyph by glyph under an alpha gradient (0x006c78f0): whole
                // before the start, then two steps of alpha / length down a
                // glyph, none past the ramp. Spaces draw nothing and count
                // for nothing.
                float gx = x;
                const std::string& t = run.text;
                for (size_t at = 0; at < t.size();) {
                    const unsigned char lead = static_cast<unsigned char>(t[at]);
                    const size_t n = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xe ? 3
                                   : (lead >> 3) == 0x1e ? 4 : 1;
                    const std::string glyph = t.substr(at, n);
                    at += n;
                    const float gw = font->CalcTextSizeA(size, FLT_MAX, 0.0f, glyph.c_str()).x;
                    if (glyph != " " && glyph != "\t") {
                        const int k = gradientGlyph_++;
                        const float f = gradientAlpha(gradientStart_, gradientLength_, k);
                        if (f > 0.0f) {
                            const uint32_t a = static_cast<uint32_t>(((col >> IM_COL32_A_SHIFT) & 0xffu) * f);
                            dl->AddText(font, size, ImVec2(gx, y),
                                        (col & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT), glyph.c_str());
                        }
                    }
                    gx += gw;
                }
            }
            // Where the link landed, for the click that arrives in another
            // pass entirely. Only from the pass that draws the text itself -
            // the outline and shadow draw the same glyphs and would file the
            // same link two or three times over.
            if (dl && linkSink && !forceColor && !run.link.empty()) {
                // Into the space the click arrives in, which is not the space
                // this draws in. dispatchMouse takes DisplaySize.y - MousePos.y
                // and divides by the interface scale, so the tree is in
                // interface units with y growing upward, while every
                // coordinate here is a screen pixel with y growing down.
                // Filing the pixels would have made the hit test miss by the
                // scale factor and by the whole height of the screen.
                linkSink->addLinkRect(linkRectFromDraw(
                    linkOwner, run.link, run.linkText, x, y, runW, size,
                    linkScreenH_, linkScale_));
            }
            x += runW;
        }
        y += lineH;
    }
    return y - at.y;
}

float WidgetRenderer::drawSimpleHtml(ImDrawList* dl, WidgetTree& tree,
                                     const Widget& w, float ws,
                                     float x0, float y0, float x1) {
    const float boxW = x1 - x0;
    float y = y0;
    for (const HtmlBlock& b : parseSimpleHtml(w.text, w.htmlLinkFormat)) {
        // A heading's own font, where it has one (0x0096cc90).
        const Widget* heading = b.element >= 1 && b.element <= 3 ? tree.get(w.htmlHeadingFont[b.element - 1]) : nullptr;
        const Widget& of = heading && !heading->fontFace.empty() ? *heading : w;
        ImFont* font = interfaceFaceOrDefault(of.fontFace);
        const float size = interfaceFontSize(of.fontHeight) * ws;
        const float spacing = of.lineSpacing * ws;
        const float wrapW = boxW > size ? boxW : 0.0f;
        const float indent = of.indentedWordWrap ? kIndentedWrapPixels : 0.0f;
        const std::string& align = b.align.empty() ? of.justifyH : b.align;
        if (b.kind == HtmlBlock::Kind::Image) {
            // The size the tag asked for, the picture's own where it asked
            // nothing, and the other side in proportion where it gave one.
            float iw = 0.0f, ih = 0.0f;
            textureSize(b.src, iw, ih);
            float dw = b.width, dh = b.height;
            if (dw <= 0.0f && dh <= 0.0f) { dw = iw; dh = ih; }
            else if (dw <= 0.0f) dw = ih > 0.0f ? dh * iw / ih : dh;
            else if (dh <= 0.0f) dh = iw > 0.0f ? dw * ih / iw : dw;
            dw *= ws;
            dh *= ws;
            if (dw <= 0.0f || dh <= 0.0f) {
                // Nothing to size it by: the tag gave no size and the file
                // could not be read. Said once, or it is just a gap.
                static std::set<std::string> saidPicture;
                if (saidPicture.insert(b.src).second) {
                    LOG_WARNING("SimpleHTML '", w.name.empty() ? "(unnamed)" : w.name,
                                "': picture '", b.src, "' does not resolve and "
                                "the tag gives no size, so it is left out");
                }
                continue;
            }
            // Never wider than the page, and narrowed in proportion so the
            // picture is smaller rather than squashed.
            if (boxW > 0.0f && dw > boxW) { dh *= boxW / dw; dw = boxW; }
            float ix = x0;
            if (align == "CENTER") ix = x0 + (boxW - dw) * 0.5f;
            else if (align == "RIGHT") ix = x1 - dw;
            VkDescriptorSet tex = dl ? resident(b.src) : kMissing;
            if (tex != kMissing) {
                dl->AddImage(reinterpret_cast<ImTextureID>(tex), ImVec2(ix, y),
                             ImVec2(ix + dw, y + dh), ImVec2(0, 0), ImVec2(1, 1),
                             IM_COL32(255, 255, 255,
                                      static_cast<int>(w.drawAlpha * 255.0f)));
            }
            y += dh;
            continue;
        }
        const float* color = of.color;
        if (of.hasShadow && dl) {
            drawMarkupText(dl, font, size, w.effScale,
                           ImVec2(x0 + of.shadowX * ws, y - of.shadowY * ws),
                           shadowColor(of, color[3], w.drawAlpha), w.drawAlpha,
                           b.text, wrapW, false, align.c_str(), true, nullptr, 0, indent, spacing);
        }
        float h = drawMarkupText(dl, font, size, w.effScale, ImVec2(x0, y),
                                 packColor(color, w.drawAlpha), w.drawAlpha * color[3], b.text,
                                 wrapW, false, align.c_str(), false, &tree, w.id, indent, spacing);
        // A break at the end of a block finishes its last line rather than
        // opening another: "text<BR/></P>" is one line, and a lone <BR/>
        // between paragraphs is one blank line, not two.
        if (!b.text.empty() && b.text.back() == '\n') h -= size + spacing;
        y += h;
    }
    return y - y0;
}

void WidgetRenderer::sizeSimpleHtmlWidget(WidgetTree& tree, Widget* w) {
    // Laid out as the draw lays it out, at the scale it is drawn at, and kept
    // in interface units: how far the page's text reaches below its top
    // (0x0096cc90 stacks its paragraphs from there), which is what its scroll
    // frame's range is made of (WidgetTree::scrollContentExtent).
    const float s = tree.uiScale();
    float height = 0.0f;
    if (!w->text.empty() && s > 0.0f) {
        const float ws = s * (w->effScale > 0.0f ? w->effScale : 1.0f);
        const float boxW = w->rectW * s;
        if (looksLikeSimpleHtml(w->text)) {
            height = drawSimpleHtml(nullptr, tree, *w, ws, 0.0f, 0.0f, boxW);
        } else if (ImFont* font = interfaceFaceOrDefault(w->fontFace)) {
            const float size = interfaceFontSize(w->fontHeight) * ws;
            height = drawMarkupText(nullptr, font, size, w->effScale, ImVec2(0.0f, 0.0f), 0u, 1.0f,
                                    w->text, boxW > size ? boxW : 0.0f, false, w->justifyH.c_str());
            // ItemTextFrame sets "\n"..text.."\n\n"; 0x006c7b10 lays out no
            // line after the last break, the one before it is a blank line:
            // the page that fits has range 0, a longer one scrolls (V563, T444).
            height = std::max(0.0f, height - static_cast<float>(trailingBreakLinesDropped(w->text)) * size);
        }
        height /= s;
    }
    w->htmlTextHeight = height;
}

void WidgetRenderer::drawBackdrop(ImDrawList* dl, const Widget& w, DrawPart part, float scale,
                                  float x0, float y0, float x1, float y1) {
    // Textures of the frame in BACKGROUND and BORDER, which it can have disabled.
    const DrawLayer layer = part == DrawPart::Ground ? DrawLayer::Background : DrawLayer::Border;
    if ((w.drawLayersOff >> static_cast<unsigned>(layer)) & 1u) return;
    // Background sits inside the insets, which is what keeps it from showing
    // through the border drawn over it. The insets are interface units and the
    // rect is pixels, so they are scaled here - without it a tooltip's border
    // was half its proper thickness on a 1528-tall display and would be twice
    // it on a short one.
    const float bx0 = x0 + w.insetLeft * scale;
    const float by0 = y0 + w.insetTop * scale;
    const float bx1 = x1 - w.insetRight * scale;
    const float by1 = y1 - w.insetBottom * scale;
    if (part == DrawPart::Ground && bx1 > bx0 && by1 > by0) {
        VkDescriptorSet bg = resident(w.bgFile, backdropVariantOf(w));
        const uint32_t col = packColor(w.backdropColor, w.drawAlpha);
        if (bg != kMissing) {
            // Tiling repeats the art at its own size instead of stretching it,
            // which is the difference between a stone wall and a smear.
            // In units on both sides of the division, so the art repeats at
            // its authored size rather than at a rate that changes with the
            // window.
            const float u1 = backdropRepeats(w, (bx1 - bx0) / scale);
            const float v1 = backdropRepeats(w, (by1 - by0) / scale);
            dl->AddImage(reinterpret_cast<ImTextureID>(bg), ImVec2(bx0, by0), ImVec2(bx1, by1),
                         ImVec2(0.0f, 0.0f), ImVec2(u1, v1), col);
        }
        // A backdrop with no background file has no background - only its edge.
        // Filling the rect instead painted every such frame in the backdrop
        // colour, which defaults to opaque white, and a wide one is a white
        // slab across the screen. Nothing is drawn here either while the art is
        // still being read.
    }

    if (part != DrawPart::Border) return;
    VkDescriptorSet edge = resident(w.edgeFile);
    if (edge == kMissing || w.edgeSize <= 0.0f) return;

    // The edge file is eight square tiles in a row. Measured against the art
    // rather than assumed: UI-Tooltip-Border is 128x16 and UI-DialogBox-Border
    // 256x32, both exactly eight tiles wide.
    const float e = w.edgeSize * scale;
    const uint32_t col = packColor(w.borderColor, w.drawAlpha);
    auto piece = [&](int index, float px0, float py0, float px1, float py1) {
        const float u0 = index / 8.0f, u1 = (index + 1) / 8.0f;
        dl->AddImage(reinterpret_cast<ImTextureID>(edge), ImVec2(px0, py0), ImVec2(px1, py1),
                     ImVec2(u0, 0.0f), ImVec2(u1, 1.0f), col);
    };
    // An edge is a run of square tiles, and the top and bottom ones are stored
    // on their side.
    //
    // Decoding UI-Tooltip-Border settles both points. It is 128x16 - eight
    // 16x16 tiles - and measuring each one's opacity by row and by column
    // gives: tiles 0 to 3 are all *vertical* lines, and 4 to 7 are the four
    // corners. There is no horizontal line anywhere in the file. Tiles 2 and 3
    // are the top and bottom edges kept rotated, which is why their lines sit
    // at opposite sides of the tile: rotated into place, one lands along the
    // top of its strip and the other along the bottom.
    //
    // Drawing them unrotated repeats a vertical line along a horizontal edge,
    // which is a row of tick marks across the top and bottom of every tooltip.
    // Stretching one instead - which is what this did before - smears that
    // line into a gradient, which is quieter but no more correct.
    //
    // Tiled by drawing repeated quads rather than by letting the UVs run past
    // 1: the eight tiles share one texture, so a u outside its own eighth
    // samples the neighbouring corner rather than repeating.
    auto run = [&](int index, float px0, float py0, float px1, float py1,
                   bool vertical) {
        const float span = vertical ? (py1 - py0) : (px1 - px0);
        if (span <= 0.0f) return;
        // Below a couple of pixels a tile carries no visible detail, and a
        // full-width frame would ask for a thousand quads to say nothing. One
        // tile stretched over the whole span is indistinguishable there and
        // bounded - and it goes through the same loop rather than a separate
        // path, so it keeps the rotation the horizontal edges need.
        // Bounded, because this is the one thing here whose cost grows with
        // the frame it is drawing. A border tiles at its authored size, so a
        // very wide frame would ask for a quad every sixteen pixels across -
        // fine for a tooltip, and hundreds for anything full-width. Past the
        // cap the remainder is stretched, which is what this did everywhere
        // before tiling and is indistinguishable at that length.
        constexpr float kMaxTiles = 64.0f;
        float step = (e < 2.0f) ? span : e;
        if (step > 0.0f && span / step > kMaxTiles) step = span / kMaxTiles;
        const float tu0 = index / 8.0f, tu1 = (index + 1) / 8.0f;
        // Counted rather than accumulated: adding step to a float each pass
        // drifts, and the last tile's length is derived from the position.
        // step is span when the edge inset is degenerate, so it can be zero
        // and the count has to tolerate that.
        const int tileCount = (step > 0.0f)
            ? static_cast<int>(std::ceil(span / step))
            : 0;
        for (int tile = 0; tile < tileCount; ++tile) {
            const float at = static_cast<float>(tile) * step;
            // The last tile is cut short rather than overhanging, and its UVs
            // are cut with it so the art is cropped rather than squeezed into
            // the remainder.
            const float len = std::min(step, span - at);
            const float frac = len / step;
            if (vertical) {
                dl->AddImage(reinterpret_cast<ImTextureID>(edge),
                             ImVec2(px0, py0 + at), ImVec2(px1, py0 + at + len),
                             ImVec2(tu0, 0.0f), ImVec2(tu1, frac), col);
            } else {
                // Quarter-turned: the strip runs along x, so screen x walks
                // the tile's v and screen y walks its u. That puts the tile's
                // left column along the top of the strip, which is where the
                // top edge's line lives - and the bottom edge's line, sitting
                // at the opposite side of its own tile, lands along the bottom
                // by the same mapping. One rotation serves both.
                const float ax0 = px0 + at, ax1 = px0 + at + len;
                dl->AddImageQuad(reinterpret_cast<ImTextureID>(edge),
                                 ImVec2(ax0, py0), ImVec2(ax1, py0),
                                 ImVec2(ax1, py1), ImVec2(ax0, py1),
                                 ImVec2(tu0, 0.0f),  ImVec2(tu0, frac),
                                 ImVec2(tu1, frac),  ImVec2(tu1, 0.0f), col);
            }
        }
    };
    // Edges first, then corners over them, so a corner is never clipped by the
    // run it meets.
    run(0, x0,     y0 + e, x0 + e, y1 - e, true);    // left
    run(1, x1 - e, y0 + e, x1,     y1 - e, true);    // right
    run(2, x0 + e, y0,     x1 - e, y0 + e, false);   // top
    run(3, x0 + e, y1 - e, x1 - e, y1,     false);   // bottom
    piece(4, x0,     y0,     x0 + e, y0 + e);   // top-left
    piece(5, x1 - e, y0,     x1,     y0 + e);   // top-right
    piece(6, x0,     y1 - e, x0 + e, y1);       // bottom-left
    piece(7, x1 - e, y1 - e, x1,     y1);       // bottom-right
}

void WidgetRenderer::drawStatusBar(ImDrawList* dl, const Widget& w,
                                   float x0, float y0, float x1, float y1) {
    const float f = w.barFraction();
    if (f <= 0.0f) return;
    // Horizontal bars fill from the left; vertical ones from the bottom, which
    // in screen terms means growing upward from y1.
    const float fx1 = w.barVertical ? x1 : x0 + (x1 - x0) * f;
    const float fy0 = w.barVertical ? y1 - (y1 - y0) * f : y0;
    const uint32_t col = packColor(w.barColor, w.drawAlpha);

    VkDescriptorSet tex = resident(w.barTexture);
    if (tex != kMissing) {
        // The texture is cropped to the filled part rather than squashed into
        // it, so a bar at half value shows half its art at its own scale. The
        // filled part, as fractions of the bar from its top left:
        const float sx1 = w.barVertical ? 1.0f : f;
        const float sy0 = w.barVertical ? (1.0f - f) : 0.0f;
        // A rotated bar's art is turned a quarter (0x00961d70's corners: upper
        // left (0,1), lower left (1,1), upper right (0,0), lower right (1,0)).
        auto uv = [&](float sx, float sy) {
            return w.barRotatesTexture ? ImVec2(sy, 1.0f - sx) : ImVec2(sx, sy);
        };
        dl->AddImageQuad(reinterpret_cast<ImTextureID>(tex), ImVec2(x0, fy0), ImVec2(fx1, fy0),
                         ImVec2(fx1, y1), ImVec2(x0, y1), uv(0.0f, sy0), uv(sx1, sy0),
                         uv(sx1, 1.0f), uv(0.0f, 1.0f), col);
    } else if (w.barTexture.empty()) {
        dl->AddRectFilled(ImVec2(x0, fy0), ImVec2(fx1, y1), col);
    }
}

void WidgetRenderer::drawColorPicker(ImDrawList* dl, const WidgetTree& tree,
                                     const Widget& w, const Widget& picker,
                                     float screenH,
                                     float x0, float y0, float x1, float y1) {
    const float* hsv = picker.pickerHSV;

    // Finds the wheel or the bar among the picker's children, which is how a
    // thumb learns the rect it has to sit on. The thumbs carry no anchors in
    // the XML at all - Blizzard's client moves them, and so does this.
    auto sibling = [&](Widget::ColorRole role) -> const Widget* {
        for (uint32_t id : picker.children) {
            const Widget* c = tree.get(id);
            if (c && c->colorRole == role) return c;
        }
        return nullptr;
    };
    // A widget's rect in screen pixels, flipped the same way the draw loop
    // flips its own.
    const float s = tree.uiScale();
    auto rectOf = [&](const Widget& r, float& rx0, float& ry0,
                      float& rx1, float& ry1) {
        rx0 = r.left * s;
        rx1 = (r.left + r.rectW) * s;
        ry1 = screenH - r.bottom * s;
        ry0 = ry1 - r.rectH * s;
    };

    switch (w.colorRole) {
        case Widget::ColorRole::Wheel: {
            // Hue around, saturation outward, at full brightness.
            //
            // It was drawn at the brightness the bar is set to, on the reading
            // that the wheel should show the colour being chosen. The real
            // client's wheel is a fixed image and does not dim, and the reason
            // is what happens at the bottom of the bar: a colour picked on a
            // black one - a chat window's background is black - opens the wheel
            // at brightness nought, which painted the whole disc black. Every
            // hue was there and none of them could be seen, so the picker
            // looked broken and the only control that could bring it back was
            // the bar beside it.
            //
            // One fan of triangles with a colour per corner, rather than a
            // grid of flat cells.
            //
            // The cells were 48 sectors by 4 rings, each filled in its own
            // average colour, on the reading that 192 of them across a
            // 128-pixel disc is finer than the eye resolves. The colour was:
            // the seams were not. Every fill is antialiased, so each cell
            // faded out at its edge and its neighbour faded in against the
            // frame behind them both - a darker line down every sector and
            // round every ring, a wheel drawn in graph paper.
            //
            // A fan has no interior edges to seam: white in the middle, the
            // hues around the rim, and the saturation between them is the
            // rasteriser's own interpolation. It is also a quarter of the
            // geometry.
            constexpr int kSectors = 64;
            const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
            const float radius = std::min(x1 - x0, y1 - y0) * 0.5f;
            const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
            dl->PrimReserve(kSectors * 3, kSectors + 1);
            const unsigned int base = dl->_VtxCurrentIdx;
            // The middle, which is every hue at no saturation: white.
            dl->PrimWriteVtx(ImVec2(cx, cy), uv, IM_COL32_WHITE);
            for (int seg = 0; seg < kSectors; ++seg) {
                const float a = 6.2831853f * static_cast<float>(seg) / kSectors;
                const float rim[3] = {static_cast<float>(seg) / kSectors, 1.0f, 1.0f};
                float rgb[3];
                hsvToRgb(rim, rgb);
                // Screen y grows downward and the wheel's hue runs
                // anticlockwise, so the sine is negated to keep red at the
                // right and the order the same as the client's.
                dl->PrimWriteVtx(
                    ImVec2(cx + std::cos(a) * radius, cy - std::sin(a) * radius),
                    uv,
                    IM_COL32(int(rgb[0] * 255), int(rgb[1] * 255), int(rgb[2] * 255), 255));
            }
            for (int seg = 0; seg < kSectors; ++seg) {
                const unsigned int here = base + 1 + static_cast<unsigned int>(seg);
                const unsigned int next =
                    base + 1 + static_cast<unsigned int>((seg + 1) % kSectors);
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(base));
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(here));
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(next));
            }
            break;
        }
        case Widget::ColorRole::Value: {
            // Full brightness at the top down to black, in the hue and
            // saturation the wheel is showing.
            const float top[3] = {hsv[0], hsv[1], 1.0f};
            float rgb[3];
            hsvToRgb(top, rgb);
            const ImU32 hi = IM_COL32(int(rgb[0] * 255), int(rgb[1] * 255),
                                      int(rgb[2] * 255), 255);
            const ImU32 lo = IM_COL32(0, 0, 0, 255);
            dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1),
                                        hi, hi, lo, lo);
            break;
        }
        case Widget::ColorRole::WheelThumb: {
            const Widget* wheel = sibling(Widget::ColorRole::Wheel);
            if (!wheel) break;
            float wx0, wy0, wx1, wy1;
            rectOf(*wheel, wx0, wy0, wx1, wy1);
            const float cx = (wx0 + wx1) * 0.5f, cy = (wy0 + wy1) * 0.5f;
            const float radius = std::min(wx1 - wx0, wy1 - wy0) * 0.5f;
            const float angle = hsv[0] * 6.2831853f;
            const float px = cx + std::cos(angle) * hsv[1] * radius;
            const float py = cy - std::sin(angle) * hsv[1] * radius;
            const float hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
            drawThumb(dl, w, px - hw, py - hh, px + hw, py + hh);
            break;
        }
        case Widget::ColorRole::ValueThumb: {
            const Widget* bar = sibling(Widget::ColorRole::Value);
            if (!bar) break;
            float bx0, by0, bx1, by1;
            rectOf(*bar, bx0, by0, bx1, by1);
            // Value one at the top of the bar, zero at the bottom.
            const float py = by0 + (1.0f - hsv[2]) * (by1 - by0);
            const float hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
            const float cx = (bx0 + bx1) * 0.5f;
            drawThumb(dl, w, cx - hw, py - hh, cx + hw, py + hh);
            break;
        }
        case Widget::ColorRole::None:
            break;
    }
}

/// A picker thumb: its own art if the file is resident, and a plain outline
/// while it is not. The outline matters - the thumb is the only thing on the
/// wheel that says where the current colour is, and a picker that will not say
/// cannot be used at all.
void WidgetRenderer::drawThumb(ImDrawList* dl, const Widget& w,
                               float x0, float y0, float x1, float y1) {
    VkDescriptorSet tex = resident(w.texturePath);
    if (tex != VK_NULL_HANDLE && tex != kMissing) {
        dl->AddImage(reinterpret_cast<ImTextureID>(tex), ImVec2(x0, y0), ImVec2(x1, y1),
                     ImVec2(w.texCoord[0], w.texCoord[2]),
                     ImVec2(w.texCoord[1], w.texCoord[3]));
        return;
    }
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(255, 255, 255, 230), 0.0f, 0, 2.0f);
    dl->AddRect(ImVec2(x0 - 1, y0 - 1), ImVec2(x1 + 1, y1 + 1), IM_COL32(0, 0, 0, 200));
}

void WidgetRenderer::drawSlider(ImDrawList* dl, const Widget& w,
                                float x0, float y0, float x1, float y1) {
    // A slider that declared a <ThumbTexture> has a real region for its grip,
    // and the layout now moves that region to the value. Painting a second one
    // here would double it - and worse, would ignore the region's own shown
    // state: ScrollFrame_OnScrollRangeChanged hides `<bar>ThumbTexture` when the
    // list fits, and a knob painted from the file path alone stayed on a bar
    // with nothing to scroll.
    if (w.thumbRegion != 0) return;

    VkDescriptorSet thumb = resident(w.thumbTexture);
    if (thumb == kMissing) return;

    // The thumb sits at the value along the track, and is as wide as the track
    // is narrow - a scroll bar's grip is square to its channel.
    const float f = w.barFraction();
    const uint32_t col = packColor(w.barColor, w.drawAlpha);
    if (w.barVertical) {
        const float size = x1 - x0;
        // Screen y grows downward while a slider's value grows upward, so the
        // full value belongs at the top of the track.
        const float span = (y1 - y0) - size;
        const float top = y1 - size - f * span;
        dl->AddImage(reinterpret_cast<ImTextureID>(thumb), ImVec2(x0, top),
                     ImVec2(x1, top + size), ImVec2(0, 0), ImVec2(1, 1), col);
    } else {
        const float size = y1 - y0;
        const float span = (x1 - x0) - size;
        const float left = x0 + f * span;
        dl->AddImage(reinterpret_cast<ImTextureID>(thumb), ImVec2(left, y0),
                     ImVec2(left + size, y1), ImVec2(0, 0), ImVec2(1, 1), col);
    }
}

WidgetRenderer::~WidgetRenderer() {
    // Gone with the process, never destroyed against a device that may
    // already be: this object outlives the Vulkan context at shutdown.
    if (movieTexture_) {
        (void)movieTexture_->texture.release();
        movieTexture_->descriptorSet = VK_NULL_HANDLE;
    }
}

void WidgetRenderer::retireMovieTexture() {
    if (!movieTexture_) return;
    if (vkCtx_) {
        // Still bound by the frames in flight.
        auto old = std::move(movieTexture_);
        rendering::VkContext* ctx = vkCtx_;
        vkCtx_->deferAfterAllFrameFences([old, ctx]() { old->destroy(ctx->getDevice(), ctx->getAllocator()); });
    }
    movieTexture_.reset();
}

void WidgetRenderer::drawMovie(ImDrawList* dl, const Widget& w, float x0, float y0, float x1, float y1) {
    if (movie::owner() != w.id) return;
    auto retire = [this]() { retireMovieTexture(); };
    if (movieGeneration_ != movie::generation()) {
        retire();
        movieGeneration_ = movie::generation();
    }
    int pw = 0, ph = 0;
    if (vkCtx_ && movie::takeFrame(movieScratch_, pw, ph)) {
        pipeline::BLPImage image;
        image.width = pw;
        image.height = ph;
        image.data = std::move(movieScratch_);
        auto tex = std::make_shared<rendering::ImGuiTexture>(rendering::makeImGuiTexture(*vkCtx_, image));
        movieScratch_ = std::move(image.data);
        if (tex->descriptorSet != VK_NULL_HANDLE) {
            retire();
            movieTexture_ = std::move(tex);
        }
    }
    if (pw == 0) movie::pictureSize(pw, ph);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(0, 0, 0, 255));
    if (!movieTexture_ || pw <= 0 || ph <= 0) return;
    // The whole picture, as large as it fits, centred.
    const float bw = x1 - x0, bh = y1 - y0;
    const float scale = std::min(bw / static_cast<float>(pw), bh / static_cast<float>(ph));
    const float dw = static_cast<float>(pw) * scale, dh = static_cast<float>(ph) * scale;
    const float dx = x0 + (bw - dw) * 0.5f, dy = y0 + (bh - dh) * 0.5f;
    dl->AddImage(reinterpret_cast<ImTextureID>(movieTexture_->descriptorSet), ImVec2(dx, dy), ImVec2(dx + dw, dy + dh));
}

// The pictures of a cooldown (0x00ad139c, 0x00ad13a0).
static const std::string kCooldownStar = "Interface\\Cooldown\\star4.blp";
static const std::string kCooldownEdge = "Interface\\Cooldown\\edge.blp";

void WidgetRenderer::drawCooldown(ImDrawList* dl, const Widget& w,
                                  float x0, float y0, float x1, float y1) {
    if (!w.cooldown.drawn) return;
    const uint32_t now = cooldown_sweep::msOf(core::appTimeSeconds());
    const auto at = [&](const cooldown_sweep::Point& p) {
        return ImVec2(x0 + (x1 - x0) * p.u, y0 + (y1 - y0) * p.v);
    };
    const auto quad = [&](VkDescriptorSet tex, const std::array<cooldown_sweep::Point, 4>& uv, uint32_t col) {
        dl->AddImageQuad(reinterpret_cast<ImTextureID>(tex), ImVec2(x0, y0), ImVec2(x1, y0), ImVec2(x1, y1),
                         ImVec2(x0, y1), ImVec2(uv[0].u, uv[0].v), ImVec2(uv[1].u, uv[1].v),
                         ImVec2(uv[3].u, uv[3].v), ImVec2(uv[2].u, uv[2].v), col);
    };
    if (w.cooldown.flashing) {
        // The star, added on in light blue (0x0050a0ff), for its second.
        const uint32_t elapsed = now - w.cooldown.startMs;
        if (elapsed >= w.cooldown.durationMs) return;
        const VkDescriptorSet star = resident(kCooldownStar);
        if (star == kMissing) return;
        const auto f = cooldown_sweep::flash(elapsed);
        const float tint[4] = {80.0f / 255.0f, 160.0f / 255.0f, 1.0f, f.alpha};
        rendering::setImGuiBlend(dl, rendering::ImGuiBlend::Add);
        quad(star, cooldown_sweep::turned(f.angle, f.scale), packColor(tint, w.drawAlpha));
        rendering::setImGuiBlend(dl, rendering::ImGuiBlend::Blend);
        return;
    }
    const float progress = cooldown_sweep::progress(w.cooldown, w.cooldownReverse, now);
    if (progress < 0.0f) return;

    // The shade, a fan round the middle: straight to the rect's own sides, so
    // there is nothing to clip, and no softened edges to show where its
    // triangles meet. Black at 0xa0 of the frame's alpha (0x005ec790).
    std::array<cooldown_sweep::Point, 10> rim;
    const int n = cooldown_sweep::rim(progress, w.cooldownReverse, rim);
    const float shade[4] = {0.0f, 0.0f, 0.0f, 160.0f / 255.0f};
    const uint32_t col = packColor(shade, w.drawAlpha);
    const ImVec2 white = ImGui::GetFontTexUvWhitePixel();
    dl->PrimReserve((n - 1) * 3, n + 1);
    const unsigned int first = dl->_VtxCurrentIdx;
    dl->PrimWriteVtx(at({0.5f, 0.5f}), white, col);
    for (int i = 0; i < n; ++i) dl->PrimWriteVtx(at(rim[i]), white, col);
    for (int i = 1; i < n; ++i) {
        dl->PrimWriteIdx(static_cast<ImDrawIdx>(first));
        dl->PrimWriteIdx(static_cast<ImDrawIdx>(first + i));
        dl->PrimWriteIdx(static_cast<ImDrawIdx>(first + i + 1));
    }

    if (w.cooldownDrawEdge) {
        if (const VkDescriptorSet edge = resident(kCooldownEdge); edge != kMissing) {
            const float full[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            quad(edge, cooldown_sweep::turned(cooldown_sweep::edgeAngle(progress),
                                             w.effScale > 0.0f ? w.effScale * textScreen().uiScale : 1.0f),
                 packColor(full, w.drawAlpha));
        }
    }
}

void WidgetRenderer::render(WidgetTree& tree, float screenW, float screenH) {
    layout(tree, screenW, screenH);
    draw(tree, screenW, screenH);
}

void WidgetRenderer::layout(WidgetTree& tree, float screenW, float screenH) {
    if (!tree.hasTooltipSizer()) {
        tree.setTooltipSizer([this, &tree, alive = std::weak_ptr<bool>(alive_)](Widget& w) {
            if (alive.expired() || !ImGui::GetCurrentContext()) return;
            if (ImFont* font = interfaceFaceOrDefault(w.fontFace)) sizeTooltipWidget(&w, font, tree);
        });
        tree.setPictureSizer([this, alive = std::weak_ptr<bool>(alive_)](const std::string& path, float& w, float& h) {
            return !alive.expired() && assets_ && textureSize(path, w, h);
        });
        tree.setTextureSizer([this, alive = std::weak_ptr<bool>(alive_)](Widget& w) {
            if (!alive.expired()) sizeTextureWidget(&w);
        });
    }
    linkScreenH_ = screenH;
    linkScale_ = tree.uiScale();
    // Every descriptor set in this cache belongs to the context, which frees
    // them all together. Drawing with one afterwards is a fault the GPU answers
    // by resetting, so the cache goes when they do - at the cost of re-uploading
    // whatever is on screen.
    if (vkCtx_) {
        const uint32_t generation = vkCtx_->uiTextureGeneration();
        if (generation != uiTextureGenerationSeen_) {
            uiTextureGenerationSeen_ = generation;
            if (!textures_.empty()) {
                LOG_WARNING("The UI textures were destroyed; dropping ",
                            textures_.size(),
                            " cached textures rather than drawing with the "
                            "descriptor sets that went with them");
                textures_.clear();
            }
        }
    }

    static const std::vector<std::string> kSuppressed = frameXmlSuppressedFrames();
    // Which of these never resolved, said once a few seconds in.
    //
    // A name that matches no frame suppresses nothing, silently - the window
    // it was meant to hide keeps opening beside this client's own, and the
    // list looks complete. Reported late rather than at load because several
    // of these frames belong to addons that are not loaded until something
    // asks for them, and a name is only wrong if it is still unresolved after
    // the interface has settled.
    static bool reportedUnresolved = false;
    static double firstSeen = 0.0;
    const double now = core::appTimeSeconds();
    if (firstSeen == 0.0) firstSeen = now;

    // Resolved once and kept, because findByName is a linear scan over every
    // widget with a string compare on each. Sixty-two names against several
    // thousand FrameXML widgets is a few hundred thousand comparisons a frame,
    // every frame, for a list that barely changes - the cost arrived with the
    // list, which grew from fifteen names to sixty-two in one sitting.
    //
    // The id is verified against the name before use, so a slot reused by a
    // different frame re-resolves rather than hiding the wrong one. Names that
    // do not resolve are retried on a timer, not per frame: several belong to
    // load-on-demand addons and only appear once something asks for them.
    static std::vector<uint32_t> resolved(kSuppressed.size(), 0);
    static double lastRetry = 0.0;
    const bool retryMisses = (now - lastRetry) > 1.0;
    if (retryMisses) lastRetry = now;

    for (size_t i = 0; i < kSuppressed.size(); ++i) {
        const std::string& name = kSuppressed[i];
        Widget* w = (resolved[i] != 0) ? tree.get(resolved[i]) : nullptr;
        if (w && w->name != name) w = nullptr;   // that slot is someone else now
        if (!w && (resolved[i] != 0 || retryMisses)) {
            w = tree.findByName(name);
            resolved[i] = w ? w->id : 0;
        }
        if (w) w->shown = false;
    }
    // Suppression is a drawing decision and nothing more. A frame hidden here
    // keeps every event it registered, and the frame dispatch does not filter
    // on visibility - rightly, because that is how the real client behaves and
    // FrameXML relies on it, registering and unregistering in OnShow/OnHide
    // where it wants otherwise.
    //
    // So a suppressed window is still running its handlers on every event this
    // client fires, and can still raise from one. Eighteen of them are live
    // this way. When judging whether a fault in some window can be reached, the
    // question is whether its events are fired, never whether it is on screen.
    //
    // What they do *not* run is OnShow and OnHide, and that is worth keeping
    // that way. LuaEngine::updateVisibility reports a change by comparing
    // `visible` against what it last reported, and the application calls it
    // after this render - so a frame that a handler showed earlier in the same
    // iteration is already false again by the time it looks, and never counts
    // as having appeared.
    //
    // That ordering is load-bearing rather than incidental. LootFrame_OnHide
    // calls CloseLoot(), which releases the loot on the server. Report
    // visibility before this runs and every suppressed loot window would show
    // for an instant, hide, and take the player's loot with it - through the
    // client's own loot window, which is the one actually on screen.

    if (!reportedUnresolved && (now - firstSeen) > 20.0) {
        reportedUnresolved = true;
        static const std::vector<std::string> kLazy = frameXmlLazySuppressedFrames();
        for (const std::string& name : kSuppressed) {
            // A frame from a load-on-demand addon is absent until that addon is
            // asked for, which is not a fault and must not read as one.
            if (std::find(kLazy.begin(), kLazy.end(), name) != kLazy.end()) continue;
            if (!tree.findByName(name)) {
                LOG_WARNING("FrameXML: nothing is named '", name,
                            "' - that suppression is doing nothing, and "
                            "whatever it was meant to hide is still shown");
            }
        }
    }

    // Timed one pass at a time, under WOWEE_FRAME_PROFILE.
    //
    // This function is 5ms of a 23ms frame - a fifth of it - and the stage
    // around it cannot see inside. Two guesses at which part were both wrong:
    // the offscreen character renders turned out to be 0.47ms between them,
    // and the two say-once diagnostics at the end turned out to be nothing at
    // all. So it is measured rather than reasoned about.
    static const bool profile = core::envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    struct PassTimes {
        double sizing = 0.0, solve = 0.0;
        int frames = 0;
        double reportedAt = 0.0;
    };
    static PassTimes times;
    const auto mark = [&](double& into, auto&& fn) {
        if (!profile) { fn(); return; }
        const auto t0 = std::chrono::steady_clock::now();
        fn();
        into += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
    };

    // Labels and textures, in a single scan; see sizeArtAndText.
    //
    // Tooltips are not sized here any more. This pass runs before FrameXML's
    // OnUpdate handlers, and the micro button's tooltip is rebuilt by one of
    // them every frame, so sizing it here measured the lines it had last
    // frame and the draw then measured the lines it has now - two answers per
    // frame, and the tooltip flicked between the two widths they gave it.
    // WidgetRenderer::draw sizes them once, after FrameXML has finished.
    mark(times.sizing, [&] { sizeArtAndText(tree); });

    mark(times.solve, [&] { tree.layout(screenW, screenH); });

    if (profile) {
        ++times.frames;
        if (times.reportedAt == 0.0) times.reportedAt = now;
        if (now - times.reportedAt > 10.0 && times.frames > 0) {
            const double n = times.frames;
            LOG_WARNING("  WidgetRenderer::layout over ", times.frames,
                        " frames: sizing ", times.sizing / n,
                        "ms, anchor solve ", times.solve / n,
                        "ms/frame, over ", tree.size(), " widgets");
            LOG_WARNING("    of that solve: anchor walk ", tree.lastWalkMs(),
                        "ms, draw order ", tree.lastDrawOrderMs(),
                        "ms (last frame); ", tree.cleanPasses(), " of ",
                        tree.totalPasses(),
                        " passes had nothing to lay out; ", tree.lastVisibleCount(),
                        " of ", tree.size(), " widgets were visible");
            tree.resetPassCounts();
            times = PassTimes{};
            times.reportedAt = now;
        }
    }

    // The two below are diagnostics, and each says a given name once and
    // never again. Both walk every widget in the tree, and the first walks
    // each font string's parent chain on top of that, so between them they
    // were 4.98ms of a 21ms frame - a fifth of the frame spent, once the
    // interface had settled, confirming there was nothing to report.
    //
    // On a timer instead, the way the unresolved-suppression retry above is
    // and for the same reason. Text changes while the game runs, so they
    // cannot simply stop; a few times a second catches the same labels and
    // costs nothing measurable.
    static double lastReportScan = 0.0;
    if (now - lastReportScan > 1.0) {
        lastReportScan = now;
        reportOverflowingText(tree);
        reportLetteredAmounts(tree);
    }
}

/// Labels whose glyphs are wider than the rect they were given.
///
/// A font string with no width of its own is measured and the rect it gets is
/// that measurement, so the two agree by construction - unless the draw and the
/// measure disagree about the face or the size, and then the text runs out of
/// its own right edge. Where the label is anchored so that its right edge is
/// something else's left edge, that overspill lands on top of whatever is
/// there: the backpack's coin amounts are drawn over the coins that way.
///
/// Named nothing in particular so it catches whichever label it happens to be,
/// and each name is said once.
/// Labels holding a coin amount with a letter on the end of it.
///
/// "19g", "81s", "56c" - WoW writes the amount and the coin's picture, and the
/// only thing in the interface that writes the letter is the colourblind branch
/// of MoneyFrame_Update. Reported over three passes as letters beside the coins
/// in the backpack, and turning that branch off did not stop it, so whatever
/// writes them is somewhere else. This says which label holds one, by name.
void WidgetRenderer::reportLetteredAmounts(WidgetTree& tree) {
    for (size_t id = 1; id < tree.size(); ++id) {
        const Widget* w = tree.get(static_cast<uint32_t>(id));
        if (!w || w->kind != WidgetKind::FontString || w->text.empty()) continue;
        // A run of digits with a single g, s or c after it and nothing else.
        const std::string& s = w->text;
        const char last = s.back();
        if (last != 'g' && last != 's' && last != 'c') continue;
        if (s.size() < 2) continue;
        bool digits = true;
        for (size_t i = 0; i + 1 < s.size(); ++i) {
            if (s[i] < '0' || s[i] > '9') { digits = false; break; }
        }
        if (!digits) continue;

        static std::set<std::string> said;
        const std::string key = w->name.empty() ? std::string("(unnamed)") : w->name;
        if (!said.insert(key).second) continue;
        LOG_WARNING("Coin amount written with a letter: ", key, " holds \"", s,
                    "\" - WoW writes the amount and the coin's picture, and only "
                    "MoneyFrame_Update's colourblind branch writes the letter. "
                    "ENABLE_COLORBLIND_MODE is \"", "0", "\" here, so this came "
                    "from somewhere else");
    }
}

void WidgetRenderer::reportOverflowingText(WidgetTree& tree) {
    for (size_t id = 1; id < tree.size(); ++id) {
        const Widget* w = tree.get(static_cast<uint32_t>(id));
        if (!w || w->kind != WidgetKind::FontString) continue;
        if (!w->autoSized || w->text.empty() || w->rectW <= 0.0f) continue;
        // On screen only. A hidden label's rect is whatever it was last solved
        // to, and the full pass does not solve hidden frames - so one measured
        // on demand while its page was still being built keeps that answer.
        // The retired voice chat page was reported at every login this way:
        // its message was measured inside a one-unit frame during OnLoad, the
        // frame was then sized to the text, and the page was never shown to
        // lay out again.
        if (!w->visible) continue;

        // Against the width this label was measured to need, not against a
        // fresh measurement: a label stretched between two anchors is given
        // their span and is legitimately narrower than its text, which is
        // ordinary clipping and not what this is for. What is worth saying is
        // a label that asked for a width, was measured, and then got a rect
        // narrower than the answer.
        //
        // A pixel of slack, because rounding between the two is not a fault.
        // Through the scale its chain is drawn at: the rect is in scaled units
        // and the measurement is not, so a frame that has been scaled down -
        // every boss frame is - would otherwise read as an overflow when it is
        // simply smaller.
        float chainScale = 1.0f;
        for (uint32_t up = static_cast<uint32_t>(id), guard = 0;
             up != 0 && guard <= tree.size(); ++guard) {
            const Widget* node = tree.get(up);
            if (!node) break;
            chainScale *= node->scale;
            up = node->parent;
        }
        const float drawn = w->width * chainScale;
        if (w->width <= 0.0f || w->rectW >= drawn - 1.0f) continue;

        static std::set<std::string> said;
        const std::string key = w->name.empty() ? std::string("(unnamed)") : w->name;
        if (!said.insert(key).second) continue;
        LOG_WARNING("Text wider than its rect: ", key, " \"", w->text,
                    "\" draws ", drawn, " into ", w->rectW,
                    " - fontHeight=", w->fontHeight,
                    " size=", interfaceFontSize(w->fontHeight),
                    " face=", w->fontFace.empty() ? "(default)" : w->fontFace.c_str(),
                    " currentFontSize=", ImGui::GetFontSize(),
                    " scale=", tree.uiScale(),
                    " - whatever its right edge is anchored to is being drawn over");
    }
}

// What is on screen, and what should be but is not.
//
// None of this draws anything. It is the instrumentation the FrameXML
// transition is being carried out with: a list of every drawn widget with its
// rect and its text, so a stray label can be traced back to the frame that put
// it there; a check that the elements handed over actually arrived; and a
// report of frames FrameXML is drawing that no element accounts for.
//
// Split out of draw() because it was 536 of its 1193 lines - a function named
// draw that spent nearly half its length not drawing.
namespace {

/// WOWEE_WIDGET_DUMP - how much this renderer says about what it drew.
///
/// 1 lists what is drawn; 2 lists every named widget whether drawn or not,
/// which is what shows a container's own rect - a frame paints nothing itself,
/// so the thing that mispositioned everything under it never appears in a list
/// of what was painted. 3 and 4 outline widgets in place, and 5 draws ImGui's
/// own font atlas as a control.
///
/// Read once. It was a static local of draw(), which is where the reporting
/// used to live too; the reporting moved out and the drawing still needs it.
int widgetDumpLevel() {
    static const int level = [] {
        const char* v = std::getenv("WOWEE_WIDGET_DUMP");
        if (!v || !*v) return 0;
        return std::atoi(v);
    }();
    return level;
}

}  // namespace

void WidgetRenderer::reportWidgetDiagnostics(WidgetTree& tree,
                                             const std::vector<const Widget*>& order,
                                             float s, float screenW, float screenH) {
    // What is actually on screen, named, once, when asked for.
    //
    // A stray label is very hard to identify from a screenshot: the text says
    // what it says, and nothing says which frame put it there. This lists every
    // drawn widget with its name, its rect and its text, which turns "what is
    // that in the middle of the screen" into one line of log.
    // 1 lists what is drawn; 2 lists every named widget whether drawn or not,
    // which is what shows a container's own rect - a frame paints nothing
    // itself, so the thing that mispositioned everything under it never
    // appears in a list of what was painted.
    // Not on the first frame. Textures upload a few per frame, so a dump taken
    // immediately reports nothing resident and says only that the load had not
    // finished - which is true and useless. A couple of seconds in, what is
    // missing is missing for a reason.
    static int framesSeen = 0;
    static bool dumped = false;
    ++framesSeen;

    // Did the elements handed over actually arrive?
    //
    // Reported without being asked for, because the alternative is reading a
    // screenshot for whether a frame is present, hidden, or laid out to
    // nothing - three failures that look identical from outside and quite
    // different here. Late enough that textures have had time to upload.
    //
    // Twice: once when the interface has finished loading, and again once the
    // player is in the world. Those are two different pictures, because
    // FrameXML repositions and hides frames from PLAYER_ENTERING_WORLD - at
    // load every frame is still where its XML put it. Reading a load-time
    // report as though it described the running game cost several rounds of
    // chasing a durability frame that had already been moved by the time
    // anyone could see it.
    static int passesDone = 0;
    static int worldFrame = 0;
    if (worldFrame == 0 && frameXmlWorldEntered()) worldFrame = framesSeen;
    const bool loadPass  = (passesDone == 0 && framesSeen > 120);
    // Well after world entry, not just after it: FrameXML is loaded at world
    // entry rather than at startup, so a second pass a hundred frames later
    // lands in the same moment as the first and reports the same picture.
    const bool worldPass = (passesDone == 1 && worldFrame != 0 &&
                            framesSeen > worldFrame + 600);
    // The first time the character sheet is open, ask for a report of its own
    // accord. Its labels only exist to be looked at while it is up, and no
    // automatic checkpoint ever coincides with that.
    static bool sawCharacterSheet = false;
    if (!sawCharacterSheet) {
        if (const Widget* sheet = tree.findByName("CharacterFrame");
            sheet && sheet->visible) {
            sawCharacterSheet = true;
            frameXmlRequestCheck();
        }
    }

    // Frames FrameXML puts on screen that no element accounts for.
    //
    // Every frame around it, and this runs every frame rather than on the
    // checkpoints below, because the ones worth catching are the ones that are
    // only up for a moment: the zone banner fades in on a crossing and was
    // drawn beside this client's own for months without any check mentioning
    // it. A checkpoint pass would have to land inside the fade to see it.
    //
    // frameXmlReportUnaccountedElements cannot find these. It iterates the
    // element list, so it reports gaps among names somebody already thought of,
    // and zone text was not an element at all. This asks the question from the
    // other end - what is on screen - which is the end that needs no foresight.
    //
    // Said once per name, ever. A frame that is legitimately unlisted costs one
    // line for the life of the process.
    {
        static const std::set<std::string> accounted = [] {
            const auto all = frameXmlAccountedFrames();
            return std::set<std::string>(all.begin(), all.end());
        }();
        static std::set<std::string> said;
        // UIParent's own children only: every panel hangs off it, and the parts
        // inside a panel are that panel's business rather than the takeover's.
        //
        // The id is cached because findByName scans the tree backwards and
        // UIParent is built early, so looking it up by name every frame walks
        // almost the whole tree - a cost worth paying nowhere, least of all for
        // a diagnostic. Re-resolved if it ever stops naming UIParent, which is
        // what a rebuilt tree would look like from here.
        static uint32_t rootId = 0;
        const Widget* root = rootId ? tree.get(rootId) : nullptr;
        if (!root || root->name != "UIParent") {
            root = tree.findByName("UIParent");
            rootId = root ? root->id : 0;
        }
        if (root) {
            for (const uint32_t childId : root->children) {
                const Widget* w = tree.get(childId);
                if (!w || !w->visible || w->name.empty()) continue;
                if (w->rectW <= 0.0f || w->rectH <= 0.0f) continue;
                if (accounted.count(w->name) || said.count(w->name)) continue;
                said.insert(w->name);
                LOG_WARNING("FrameXML: '", w->name, "' is on screen and no "
                            "element accounts for it - if this client draws the "
                            "same thing, both are up");
            }
        }
    }

    const bool askedFor = frameXmlTakeCheckRequest();
    if (loadPass || worldPass || askedFor) {
        if (!askedFor) ++passesDone;
        const char* when = askedFor ? "on request" : (loadPass ? "at load" : "in world");

        // Before reporting anything, give back any element whose top-level
        // frame does not exist. Handing one over hides this client's own, so a
        // panel that did not build is not a worse panel - it is no panel, with
        // no way back to the one that worked. Only in world: at load a panel
        // that builds on demand has not been asked for yet.
        if (worldPass || askedFor) {
            const int given = frameXmlReleaseUnbuiltElements(
                [&tree](const std::string& name) { return tree.findByName(name) != nullptr; });
            if (given > 0) {
                LOG_WARNING("FrameXML: ", given, " element(s) handed back; this "
                            "client draws them for the rest of the session");
            }
        }

        // The whole report at warning when somebody typed /fxcheck, and at
        // debug when it runs by itself at load and on entering the world: two
        // screens of frame states on every session, in a log whose warnings are
        // meant to be the things worth reading. WOWEE_LOG_LEVEL=debug brings the
        // automatic ones back.
        const core::LogLevel checkLevel =
            askedFor ? core::LogLevel::WARNING : core::LogLevel::DEBUG;
        auto report = [checkLevel](auto&&... parts) {
            core::Logger::getInstance().at(checkLevel,
                                           std::forward<decltype(parts)>(parts)...);
        };
        const std::vector<std::string> wanted = frameXmlCheckFrames();
        if (!wanted.empty()) {
            report("FrameXML takeover check ", when, ", on ", screenW, "x", screenH,
                        " px (scale ", s, "):");
            // Anything that landed off the screen, whoever it belongs to.
            //
            // A frame in the wrong place is only findable by name if you can
            // guess the name, and the thing that looks wrong on screen is
            // rarely the thing you would have thought to check. Position is
            // the question actually being asked, so ask it of everything.
            int offscreen = 0;
            for (size_t id = 1; id < tree.size(); ++id) {
                const Widget* w = tree.get(static_cast<uint32_t>(id));
                if (!w || !w->visible || w->name.empty()) continue;
                if (w->rectW <= 0.0f || w->rectH <= 0.0f) continue;
                const float l = w->left * s, b = w->bottom * s;
                const float r = (w->left + w->rectW) * s;
                const float t = (w->bottom + w->rectH) * s;
                if (l < screenW && r > 0.0f && b < screenH && t > 0.0f) continue;
                if (++offscreen > 12) break;
                report("  OFF SCREEN ", w->name, " rect=(", w->left, ",",
                            w->bottom, " ", w->rectW, "x", w->rectH, ")");
            }
            if (offscreen > 12) report("  ... and more");

            // Shown, and no size to be shown at.
            //
            // The off-screen scan above skips these deliberately - a rect of
            // zero is not off screen - so a frame that is laid out, told to
            // draw, and occupies nothing has been the one shape this check
            // could not see. It is a real signature rather than a curiosity:
            // uidropdownmenu asks for "uiscale", an exact-match CVar read
            // answered "0" for it, and every dropdown in the interface opened
            // at SetScale(0) - built, shown, and drawing nothing. Anything
            // that multiplies into a size can do that.
            //
            // Only where a size was ASKED FOR and did not survive. A frame
            // declared with no size of its own is sized by its anchors or not
            // at all, and plenty are deliberately sizeless - reporting those
            // would print a page every run, which trains the reader to skip
            // the whole check, the way the three shared UIParents would have.
            //
            // Declared non-zero and resolved to zero is unambiguous. The rect
            // carries the effective scale, so a zero anywhere up the scale
            // chain lands here and nowhere else.
            {
                int flat = 0;
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.get(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->name.empty()) continue;
                    if (w->width <= 0.0f && w->height <= 0.0f) continue;
                    if (w->rectW > 0.0f && w->rectH > 0.0f) continue;
                    if (++flat > 10) break;
                    report("  NO SIZE ", w->name, " asks for ", w->width,
                                "x", w->height, " and resolves to ", w->rectW,
                                "x", w->rectH, " (scale ", w->effScale, ")");
                }
                if (flat > 10) report("  ... and more");
            }

            // Visible, named, and anchored to nothing.
            //
            // An unanchored frame falls to the centre of its parent, so this
            // is what a stray panel in the middle of the screen actually is -
            // and the shape is unmistakable once looked for, where hunting it
            // by name means guessing what it is from a screenshot.
            // Names carried by more than one visible widget.
            //
            // Only the last one to take a name can be found by it, so a
            // duplicate is invisible to every lookup while both are still
            // drawn - which reads as one label rendered twice in two places.
            {
                std::map<std::string, int> seen;
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.get(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->name.empty()) continue;
                    ++seen[w->name];
                }
                int dupes = 0;
                for (const auto& [name, count] : seen) {
                    if (count < 2) continue;
                    // UIParent and WorldFrame are meant to be shared. The tree
                    // has a root of that name, the bootstrap builds a
                    // full-size one so FrameXML's own has something to fill,
                    // and FrameXML then declares it as well. Reporting the
                    // three every run trains the reader to skip the line, and
                    // the line's whole value is catching the duplicate nobody
                    // intended.
                    if (name == "UIParent" || name == "WorldFrame") continue;
                    if (++dupes > 10) break;
                    report("  DUPLICATE ", name, " - ", count,
                                " visible widgets share this name");
                }
            }

            // Two labels showing the same words.
            //
            // A duplicate that shares no name is invisible to the scan above,
            // and the interface draws plenty of labels without one - so the
            // text itself is what identifies the pair.
            {
                std::map<std::string, int> texts;
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.get(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->kind != WidgetKind::FontString) continue;
                    if (w->text.size() < 3) continue;   // too short to mean anything
                    ++texts[w->text];
                }
                int pairs = 0;
                for (size_t id = 1; id < tree.size() && pairs < 8; ++id) {
                    const Widget* w = tree.get(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->kind != WidgetKind::FontString) continue;
                    if (w->text.size() < 3 || texts[w->text] < 2) continue;
                    ++pairs;
                    report("  SAME TEXT \"", w->text, "\" on ",
                                w->name.empty() ? "(unnamed)" : w->name.c_str(),
                                " rect=(", w->left, ",", w->bottom, " ",
                                w->rectW, "x", w->rectH, ")");
                }
            }

            // Two visible labels sitting on top of each other.
            //
            // Catches a pair the text scan cannot: one still showing its XML
            // placeholder while the other has the real value reads as two
            // different strings, and by name they may share nothing at all.
            {
                std::vector<const Widget*> labels;
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.get(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->kind != WidgetKind::FontString) continue;
                    if (w->text.empty() || w->rectW <= 0.0f || w->rectH <= 0.0f) continue;
                    labels.push_back(w);
                }
                int overlaps = 0;
                for (size_t i = 0; i < labels.size() && overlaps < 8; ++i) {
                    for (size_t j = i + 1; j < labels.size() && overlaps < 8; ++j) {
                        const Widget* a = labels[i];
                        const Widget* b = labels[j];
                        const float ox = std::min(a->left + a->rectW, b->left + b->rectW) -
                                         std::max(a->left, b->left);
                        const float oy = std::min(a->bottom + a->rectH, b->bottom + b->rectH) -
                                         std::max(a->bottom, b->bottom);
                        if (ox <= 0.0f || oy <= 0.0f) continue;
                        // Meaningfully on top of each other, not merely touching:
                        // stacked bar labels share an edge by a unit or two and
                        // are not what this is looking for.
                        const float smaller = std::min(a->rectW * a->rectH,
                                                       b->rectW * b->rectH);
                        if (smaller <= 0.0f || (ox * oy) < smaller * 0.5f) continue;
                        ++overlaps;
                        report("  OVERLAPPING LABELS ",
                                    a->name.empty() ? "(unnamed)" : a->name.c_str(),
                                    " \"", a->text, "\" over ",
                                    b->name.empty() ? "(unnamed)" : b->name.c_str(),
                                    " \"", b->text, "\" at (", a->left, ",", a->bottom, ")");
                    }
                }
            }

            // Anything at all sitting over the paperdoll's rotate arrows.
            //
            // Text is drawn there and the label scan below does not see it, so
            // it is not a FontString - an edit box draws its own text and a
            // tooltip draws its lines, and neither is one.
            if (const Widget* arrow = tree.findByName("CharacterModelFrameRotateLeftButton");
                arrow && arrow->visible) {
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.get(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->id == arrow->id) continue;
                    if (w->left > arrow->left + arrow->rectW + 60.0f) continue;
                    if (w->left + w->rectW < arrow->left - 20.0f) continue;
                    if (w->bottom > arrow->bottom + arrow->rectH) continue;
                    if (w->bottom + w->rectH < arrow->bottom) continue;
                    const bool hasWords = !w->text.empty() || !w->editText.empty() ||
                                          !w->tooltipLines.empty();
                    if (!hasWords) continue;
                    report("  OVER THE ARROWS ",
                                w->name.empty() ? "(unnamed)" : w->name.c_str(),
                                " kind=", static_cast<int>(w->kind),
                                " text=\"", w->text, "\" edit=\"", w->editText,
                                "\" lines=", w->tooltipLines.size(),
                                " rect=(", w->left, ",", w->bottom, " ",
                                w->rectW, "x", w->rectH, ")");
                }
            }

            // Every label inside the character sheet while it is open.
            //
            // Something is drawn over its rotate arrows and it is not a second
            // copy of the name - the same-text and overlap scans both rule that
            // out - so the way to find it is to list what is in there.
            if (const Widget* sheet = tree.findByName("CharacterFrame");
                sheet && sheet->visible) {
                int listed = 0;
                for (size_t id = 1; id < tree.size() && listed < 24; ++id) {
                    const Widget* w = tree.get(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->kind != WidgetKind::FontString) continue;
                    if (w->text.empty()) continue;
                    if (w->left < sheet->left || w->bottom < sheet->bottom) continue;
                    if (w->left > sheet->left + sheet->rectW) continue;
                    if (w->bottom > sheet->bottom + sheet->rectH) continue;
                    ++listed;
                    report("  SHEET LABEL ",
                                w->name.empty() ? "(unnamed)" : w->name.c_str(),
                                " \"", w->text, "\" rect=(", w->left, ",", w->bottom,
                                " ", w->rectW, "x", w->rectH, ")");
                }
                // The tabs themselves, with the state that decides whether a
                // click reaches them. WoW disables the tab you are already on,
                // so exactly one being disabled is right and all of them being
                // disabled is the fault - and the label dump above cannot tell
                // those two apart.
                for (int i = 1; i <= 5; ++i) {
                    const std::string tabName = "CharacterFrameTab" + std::to_string(i);
                    const Widget* tab = tree.findByName(tabName);
                    if (!tab) {
                        report("  SHEET TAB ", tabName, " NOT BUILT");
                        continue;
                    }
                    report("  SHEET TAB ", tabName,
                                tab->shown ? " shown" : " HIDDEN",
                                tab->enabled ? " enabled" : " DISABLED",
                                " rect=(", tab->left, ",", tab->bottom,
                                " ", tab->rectW, "x", tab->rectH, ")");
                }
            }

            int orphans = 0;
            for (size_t id = 1; id < tree.size(); ++id) {
                const Widget* w = tree.get(static_cast<uint32_t>(id));
                if (!w || !w->visible || w->name.empty()) continue;
                if (w->kind != WidgetKind::Frame) continue;
                if (!w->anchors.empty()) continue;
                if (w->rectW <= 0.0f || w->rectH <= 0.0f) continue;
                if (w->parent == tree.rootId()) {
                    // The root's own children legitimately fill it.
                    if (w->rectW >= screenW / s - 1.0f) continue;
                }
                if (++orphans > 10) break;
                report("  UNANCHORED ", w->name, " rect=(", w->left, ",",
                            w->bottom, " ", w->rectW, "x", w->rectH, ")");
            }
            if (orphans > 10) report("  ... and more");

            // The next elements, so readiness can be judged before the
            // client's own version is hidden and there is no way back within
            // the run.
            std::vector<std::string> all = wanted;
            const std::vector<std::string> candidates = frameXmlCandidateFrames();
            const size_t firstCandidate = all.size();
            all.insert(all.end(), candidates.begin(), candidates.end());

            size_t index = 0;
            int quiet = 0;
            for (const std::string& name : all) {
                const bool candidate = (index++ >= firstCandidate);
                if (askedFor && candidate && index == firstCandidate + 1) {
                    report("  -- not handed over yet, for readiness --");
                }
                const Widget* w = tree.findByName(name);
                if (!w) {
                    // Distinguished so the line does not read as a failure: an
                    // aura button that does not exist yet is the normal state
                    // for a character carrying no auras - and on an automatic
                    // pass it is not worth a line at all.
                    if (frameXmlBuiltOnDemand(name)) {
                        if (askedFor) {
                            report("  ", name, " - not built yet (created when needed)");
                        }
                    } else {
                        report("  ", name, " - NOT BUILT");
                    }
                    continue;
                }
                const bool offscreen = (w->left * s > screenW) ||
                                       (w->bottom * s > screenH) ||
                                       ((w->left + w->rectW) * s < 0.0f) ||
                                       ((w->bottom + w->rectH) * s < 0.0f);
                // A status bar's numbers, because an empty bar and a bar
                // that was never given a value look identical, and the second
                // is the one that has been happening.
                std::string bar;
                if (w->isStatusBar) {
                    bar = " value=" + std::to_string(w->barValue) +
                          " of [" + std::to_string(w->barMin) + "," +
                          std::to_string(w->barMax) + "]" +
                          (w->barTexture.empty()
                               ? std::string(" NOBARTEXTURE")
                               : (w->visible && resident(w->barTexture) == kMissing
                                      ? " BARTEXNOTRESIDENT" : ""));
                }
                // Whether it can be clicked at all, which is a different
                // question from whether it is in the right place - a button
                // that takes no mouse looks identical to one whose handler
                // does nothing.
                const char* mouse = w->mouseEnabled ? " takesMouse" : "";
                // What a label actually says. A font string that is built,
                // shown and empty looks identical from every other field here,
                // and empty is the interesting case - a level with no number
                // in it is a frame that was never told the number.
                // Which slice of its atlas a texture is showing. A stack of
                // pieces cut from one file is only debuggable with these: the
                // rects can all look plausible while the slices are wrong.
                std::string slice;
                if (w->kind == WidgetKind::Texture &&
                    (w->texCoord[0] != 0.0f || w->texCoord[1] != 1.0f ||
                     w->texCoord[2] != 0.0f || w->texCoord[3] != 1.0f)) {
                    slice = " texcoord=[" + std::to_string(w->texCoord[0]) + "," +
                            std::to_string(w->texCoord[1]) + "," +
                            std::to_string(w->texCoord[2]) + "," +
                            std::to_string(w->texCoord[3]) + "]";
                }
                const std::string label =
                    (w->kind == WidgetKind::FontString)
                        ? (w->text.empty() ? std::string(" text=(empty)")
                                           : " text=\"" + w->text + "\"")
                        : std::string();
                // Where it sits in the stack, which is what decides a click
                // between a frame and the frame on top of it.
                // What kind of thing answered to the name, and how many anchors
                // it has. A frame reported at the size of a piece of text is
                // either a mislabelled region or a frame something resized, and
                // those need opposite fixes.
                const char* kindName =
                    (w->kind == WidgetKind::Texture)    ? " kind=texture"
                  : (w->kind == WidgetKind::FontString) ? " kind=label"
                                                        : "";
                const std::string anchors =
                    " anchors=" + std::to_string(w->anchors.size());
                const std::string stack =
                    " strata=" + std::to_string(static_cast<int>(w->effStrata)) +
                    " level=" + std::to_string(w->effLevel);
                // The roll call is for the asked-for check. Firing it at load
                // and again in world put four hundred and thirty nine lines
                // into a twenty-three second log, nearly half of everything
                // written, and a reader who scrolls past a page of frames that
                // are fine scrolls past the one that is not. The automatic
                // passes keep only the rows that say something is wrong; the
                // scans above them - off screen, no size, duplicate, same
                // text, overlapping - report unconditionally either way.
                const bool troubled =
                    bar.find("NOBARTEXTURE") != std::string::npos ||
                    bar.find("BARTEXNOTRESIDENT") != std::string::npos ||
                    w->rectW <= 0.0f || w->rectH <= 0.0f || offscreen ||
                    (w->visible && w->kind == WidgetKind::Texture &&
                     w->externalTexture == 0 && !w->texturePath.empty() &&
                     resident(w->texturePath, textureVariantOf(*w)) == kMissing);
                if (!askedFor && !troubled) { ++quiet; continue; }
                report("  ", name,
                            (w->visible ? " shown" : " HIDDEN"), mouse, kindName, anchors,
                            stack, bar, label, slice,
                            (w->rectW <= 0.0f || w->rectH <= 0.0f ? " NOSIZE" : ""),
                            (offscreen ? " OFFSCREEN" : ""),
                            " rect=(", w->left, ",", w->bottom, " ",
                            w->rectW, "x", w->rectH, ")",
                            // An external texture is what is actually drawn,
                            // and the path beside it is only the fallback the
                            // interface set - so the report has to say which
                            // of the two is on screen.
                            (w->externalTexture != 0 ? " LIVE" : ""),
                            // Only worth saying of something being drawn.
                            // Textures upload when first drawn, so anything
                            // hidden reports missing art whether or not the
                            // file exists - which reads as a fault and is not
                            // one. Twice now that has sent someone looking for
                            // a .blp that was on disk all along.
                            (w->visible && w->kind == WidgetKind::Texture &&
                             w->externalTexture == 0 && !w->texturePath.empty() &&
                             resident(w->texturePath, textureVariantOf(*w)) == kMissing
                                 ? " NOTRESIDENT" : ""),
                            (w->texturePath.empty() ? "" : " tex="), w->texturePath);
            }
            if (quiet > 0) {
                report("  and ", quiet, " more built, sized and on screen"
                            " (/fxcheck for the full roll call)");
            }
        }
    }

    if (widgetDumpLevel() && !dumped && framesSeen > 180) {
        dumped = true;
        // The screen it was laid out against, because a coordinate means
        // nothing without it: 1920 is the middle of one display and off
        // the edge of another.
        LOG_WARNING("WidgetDump: ", order.size(), " widgets drawn on ",
                    screenW, "x", screenH, " px, ", screenW / s, "x",
                    screenH / s, " units (scale ", s, "), ",
                    textures_.size(), " textures resident");
        for (const Widget* w : order) {
            LOG_WARNING("  ", (w->name.empty() ? "(unnamed)" : w->name),
                        " kind=", static_cast<int>(w->kind),
                        " rect=(", w->left, ",", w->bottom, " ", w->rectW, "x", w->rectH, ")",
                        " alpha=", w->drawAlpha,
                        // Whether its art has actually reached the GPU. A
                        // texture with a correct rect and nothing uploaded
                        // draws nothing at all, and looks identical in a list
                        // of what was "drawn" to one that worked.
                        (w->kind == WidgetKind::Texture && !w->solidColor
                             ? (resident(w->texturePath, textureVariantOf(*w)) == kMissing
                                    ? " NOTRESIDENT" : "")
                             : ""),
                        // The vertex colour multiplies the image, so a zero
                        // alpha here draws nothing while the widget's own alpha
                        // still reads one. And the UVs, because a collapsed
                        // pair samples a single pixel.
                        (w->kind == WidgetKind::Texture ? " rgba=" : ""),
                        (w->kind == WidgetKind::Texture ? w->color[0] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->color[1] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->color[2] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->color[3] : 0.0f),
                        (w->kind == WidgetKind::Texture ? " uv=" : ""),
                        (w->kind == WidgetKind::Texture ? w->texCoord[0] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->texCoord[1] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->texCoord[2] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->texCoord[3] : 0.0f),
                        (w->texturePath.empty() ? "" : " tex="), w->texturePath,
                        (w->text.empty() ? "" : " text='"), w->text,
                        (w->text.empty() ? "" : "'"));
        }
        if (widgetDumpLevel() >= 2) {
            LOG_WARNING("WidgetDump: every named widget, drawn or not");
            for (size_t id = 1; id < tree.size(); ++id) {
                const Widget* w = tree.get(static_cast<uint32_t>(id));
                if (!w || w->name.empty()) continue;
                LOG_WARNING("  ", w->name, " kind=", static_cast<int>(w->kind),
                            " rect=(", w->left, ",", w->bottom, " ",
                            w->rectW, "x", w->rectH, ")",
                            " anchors=", w->anchors.size(),
                            " shown=", w->shown ? 1 : 0,
                            " visible=", w->visible ? 1 : 0);
            }
        }
    }
}

void WidgetRenderer::draw(WidgetTree& tree, float screenW, float screenH) {
    if (movieTexture_ && !movie::playing()) retireMovieTexture();
    // Cleared here rather than in layout(), which is the half that runs before
    // the frame's clicks are resolved. Emptying the list there and refilling it
    // here would leave nothing to click against in between, and a chat link
    // would never be hit at all. Clicks now test the rects this pass laid down
    // last frame - a frame behind, where a link that stopped being drawn stays
    // clickable for one more, which is the smaller of the two faults.
    tree.clearLinkRects();

    // Size the tooltips again, now that FrameXML has finished with them.
    //
    // Tooltips used to be sized in the layout stage; FrameXML adds to one
    // after that, from OnUpdate handlers which run between that stage and
    // this one.
    // The micro button's carries a latency and a framerate appended every
    // frame, so the pass that decides how tall it is has never seen the lines
    // it will be drawn with. Its box came out two lines tall while six were
    // painted, and the rest hung out of the bottom over the action bar.
    //
    // Growing the box here instead was not enough: a box drawn taller is
    // still a frame the solve placed at the wrong height, so the tooltip ran
    // off the bottom of the screen rather than growing upward from its
    // anchor the way it should. So it is re-sized and re-placed - sizing sets
    // the height and resolveWidget re-applies the anchors against it, which
    // is what moves a bottom-anchored tooltip up to make room.
    {
        // WOWEE_TOOLTIP_DIAG prints what each tooltip asked for and what the
        // solve gave it. Worth keeping: it is what finally showed that the
        // sizing pass was returning early on the frames that mattered, after
        // six rounds of reasoning about the code had each been wrong.
        static const bool tipDiag = std::getenv("WOWEE_TOOLTIP_DIAG") != nullptr;
        int seenTooltip = 0, seenVisible = 0, seenWithLines = 0, sized = 0;
        // Over the widgets that may be visible, not all of them: only a
        // visible tooltip is sized, and reading isTooltip out of each of
        // 28,000 widgets was a cache miss apiece - 1.1 ms a frame.
        for (uint32_t id = tree.nextMaybeVisible(1); id != 0;
             id = tree.nextMaybeVisible(id + 1)) {
            Widget* w = tree.get(id);
            if (!w || !w->isTooltip) continue;
            ++seenTooltip;
            if (w->visible) ++seenVisible;
            if (!w->tooltipLines.empty()) ++seenWithLines;
            if (!w->visible || w->tooltipLines.empty()) continue;
            // The same face the draw uses, not a different lookup: asking for
            // "frizqt__" here and falling back to ImGui's font skipped the
            // whole pass whenever that face was not loaded, which is why four
            // builds of this changed nothing at all.
            ImFont* tipFont = interfaceFaceOrDefault(w->fontFace);
            if (!tipFont) continue;
            ++sized;
            sizeTooltipWidget(w, tipFont, tree);
            // Say so, or the re-place below does nothing.
            //
            // sizeTooltipWidget writes width and height as plain fields, and
            // resolveWidget refuses a widget whose generation already matches
            // - which after the frame's own layout pass it always does. So
            // the new height was recorded and never placed, the rect stayed a
            // frame behind the text, and the tooltip flicked between the size
            // it had and the size it wanted.
            tree.markLayoutDirty();
            const float wantW = w->width, wantH = w->height;
            tree.resolveWidget(static_cast<uint32_t>(id));

            // What the tooltip asked for against what it got, a few times a
            // second. Four rounds of reasoning about this have each been
            // wrong; the numbers say whether the re-place happens at all,
            // whether the clamp fires, and which frame the rect belongs to.
            if (tipDiag) {
                static double saidAt = 0.0;
                const double now = core::appTimeSeconds();
                if (now - saidAt > 0.4) {
                    saidAt = now;
                    LOG_WARNING("tooltip '", w->name, "' lines=", w->tooltipLines.size(),
                                " rows=", [&]{ int r = 0; for (const auto& l : w->tooltipLines) r += l.lines; return r; }(),
                                " asked ", wantW, "x", wantH,
                                " got ", w->rectW, "x", w->rectH,
                                " at (", w->left, ",", w->bottom, ")",
                                " clamped=", w->clampedToScreen ? 1 : 0,
                                " screen=", screenW, "x", screenH,
                                " scale=", tree.uiScale());
                }
            }

            // Keeping it on screen is layoutWidgetSelf's job and it already
            // does it: GameTooltipTemplate declares clampedToScreen and the
            // solve pulls a clamped frame back inside. It could not fire
            // before only because the re-place above was being refused.
        }
        // Said even when nothing matched, because "nothing matched" is what
        // the first run of this diagnostic reported by printing no lines at
        // all, and an absent line is indistinguishable from a diagnostic that
        // was never compiled in.
        if (tipDiag && seenVisible > 0) {
            static double sweepAt = 0.0;
            const double now = core::appTimeSeconds();
            if (now - sweepAt > 1.0) {
                sweepAt = now;
                LOG_WARNING("tooltip sweep: ", seenTooltip, " flagged, ",
                            seenVisible, " visible, ", seenWithLines,
                            " with lines, ", sized, " sized");
            }
        }
    }

    // The item on the cursor, drawn over everything. FrameXML never draws this
    // - in WoW the client does - so without it picking something up looked
    // exactly like nothing happening.
    if (const std::string& carried = frameXmlCursorItem(); !carried.empty()) {
        if (VkDescriptorSet icon = texture(carried); icon != kMissing) {
            ImVec2 at = ImGui::GetIO().MousePos;
            const float side = 32.0f * tree.uiScale();
            // Under a finger the pointer is the finger, and an icon drawn from
            // its tip down and to the right is under the hand carrying it.
            if (ImGui::GetIO().MouseSource == ImGuiMouseSource_TouchScreen) {
                const touch::Corner c = touch::carriedIconCorner(at.x, at.y, side);
                at = ImVec2(c.x, c.y);
            }
            ImDrawList* fg = ImGui::GetForegroundDrawList();
            fg->AddImage(reinterpret_cast<ImTextureID>(icon),
                         ImVec2(at.x, at.y),
                         ImVec2(at.x + side, at.y + side));
        }
    }

    const auto& order = tree.drawOrder();
    if (order.empty()) return;

    // Resolve textures before recording anything, and only a few per frame.
    //
    // Uploading one ends in vkDeviceWaitIdle. Doing that from inside the draw
    // loop stalls the whole device in the middle of building a frame, which is
    // the shape of problem this renderer has already been bitten by once -
    // enough synchronous submits in a row and the main loop stalls, a fence wait
    // fails, and the device is lost. Hoisting them out means the wait happens
    // between frames instead of during one, and the budget means a screen full
    // of new art costs several quiet frames rather than one very long one.
    // Once three a frame, not eight (and now a time budget - see below).
    //
    // Each one is a BLP decode, a staging buffer, a copy and a wait - and the
    // batch around them is synchronous, so the whole cost lands inside
    // uiManager->render. A live log shows that stage reaching 186ms while the
    // terrain was uploading M2 instances on the same queue, and the device was
    // lost shortly after with images reported as never having left
    // VK_IMAGE_LAYOUT_UNDEFINED.
    //
    // FrameXML wants far more distinct art than this client's own interface
    // did - icons per spellbook tab, per tracking type, per dropdown entry -
    // so the budget that was comfortable before is now reached every frame
    // during a load. Spreading the same work over more frames costs a texture
    // appearing a frame or two later, which is invisible, and shortens each
    // stall to something that cannot sit across a driver's patience.
    //
    // Counted in time, not in files. Three a frame was a frame or two for a
    // window with a few pieces of art, but the achievement panel names some
    // sixty (header, parchments, borders, shields, one icon per row), and at
    // three a frame it opened as bare text on the dark tutorial background and
    // filled in over a couple of seconds - long enough to be what a screenshot
    // of it caught. The client loads a region's file when SetTexture names it,
    // so the window is whole on the frame it first draws. Here the files are
    // still read between frames, but as many as fit in a few milliseconds of
    // decoding, which is most windows in one frame and the largest in two or
    // three, while the wait at the end stays one batch and one short copy.
    constexpr int kUploadsPerFrame = 96;
    static const double kUploadBudgetMs = [] {
        const char* v = std::getenv("WOWEE_UI_UPLOAD_MS");
        const double ms = (v && *v) ? std::atof(v) : 12.0;
        return ms > 0.0 ? ms : 12.0;
    }();
    // At least this many go every frame however slow the files are, so a run
    // of large ones still makes progress.
    constexpr int kUploadsAlways = 3;
    std::vector<std::pair<const std::string*, uint8_t>> wanted;
    wanted.reserve(kUploadsPerFrame);
    auto want = [&](const std::string& path, uint8_t variant = 0) {
        if (static_cast<int>(wanted.size()) >= kUploadsPerFrame || path.empty()) return;
        if (cachedTexture(path, variant)) return;
        for (const auto& p : wanted) if (*p.first == path && p.second == variant) return;
        wanted.emplace_back(&path, variant);
    };
    // An inline texture is named inside the text rather than in a field of
    // its own, so this pass never saw one: |TInterface\MoneyFrame\UI-GoldIcon|t
    // was parsed, given its width and drawn as nothing, because nothing had
    // ever asked for it to be uploaded. That is every coin on every sell
    // price, and the gap where each one belongs.
    //
    // The strings outlive the parse because `wanted` holds pointers into them
    // and is drained further down; a deque keeps those valid as it grows.
    std::deque<std::string> markupPaths;
    const auto wantMarkup = [&](const std::string& text) {
        // Cheap first: almost no label carries one, and parsing every string
        // on screen each frame to learn that would not pay.
        if (text.find("|T") == std::string::npos) return;
        for (const auto& run : parseMarkup(text)) {
            if (run.texture.empty()) continue;
            if (static_cast<int>(wanted.size()) >= kUploadsPerFrame) return;
            if (cachedTexture(run.texture, 0)) continue;
            markupPaths.push_back(run.texture);
            want(markupPaths.back());
        }
    };

    for (const Widget* w : order) {
        if (static_cast<int>(wanted.size()) >= kUploadsPerFrame) break;
        if (w->kind == WidgetKind::Texture && !w->solidColor)
            want(w->texturePath, textureVariantOf(*w));
        if (!w->text.empty()) wantMarkup(w->text);
        for (const auto& line : w->tooltipLines) {
            wantMarkup(line.left);
            wantMarkup(line.right);
        }
        for (const auto& m : w->messages) wantMarkup(m.text);
        // A page's pictures are named in its HTML, which is neither a field
        // of their own nor a |T escape, so neither of the above sees them.
        if (w->isSimpleHtml && looksLikeSimpleHtml(w->text)) {
            for (const HtmlBlock& b : parseSimpleHtml(w->text)) {
                if (b.kind != HtmlBlock::Kind::Image) continue;
                if (static_cast<int>(wanted.size()) >= kUploadsPerFrame) break;
                if (cachedTexture(b.src, 0)) continue;
                markupPaths.push_back(b.src);
                want(markupPaths.back());
            }
        }
        if (w->kind == WidgetKind::Frame) {
            if (w->hasBackdrop) {
                want(w->bgFile, backdropVariantOf(*w));
                want(w->edgeFile);
            }
            if (w->isStatusBar) want(w->barTexture);
            if (w->isSlider) want(w->thumbTexture);
            if (w->isCooldown) {
                want(kCooldownStar);
                if (w->cooldownDrawEdge) want(kCooldownEdge);
            }
        }
    }

    // One submit and one wait for the whole batch rather than one of each per
    // texture. Every upload used to be its own immediate submit, and with
    // FrameXML asking for hundreds of distinct files the seconds after a load
    // cost 70-140ms a frame. Batched, how many go in a frame stops mattering
    // much, which is why the budget can be larger and the burst shorter.
    //
    // Synchronous, because the draw below uses whatever was just uploaded; the
    // asynchronous form would let this frame sample an image whose copy has not
    // landed. Nothing to upload means no batch at all, so an idle frame does
    // not allocate a command buffer to record nothing into.
    if (!wanted.empty() && vkCtx_) {
        static const bool uploadDiag = std::getenv("WOWEE_UI_UPLOAD_DIAG") != nullptr;
        const auto t0 = std::chrono::steady_clock::now();
        int done = 0;
        vkCtx_->beginUploadBatch();
        for (const auto& p : wanted) {
            if (done >= kUploadsAlways &&
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() >
                    kUploadBudgetMs)
                break;
            texture(*p.first, p.second);
            ++done;
        }
        vkCtx_->endUploadBatchSync();
        if (uploadDiag) {
            LOG_WARNING("UI uploads: ", done, " of ", wanted.size(), " wanted in ",
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
                        " ms (budget ", kUploadBudgetMs, " ms)");
        }
    }

    // Interface units to pixels. The tree is laid out against a virtual screen
    // 768 units tall so a frame is the same apparent size on every display;
    // this is the one place that becomes pixels.
    const float s = tree.uiScale();

    // Instrumentation, not drawing.
    reportWidgetDiagnostics(tree, order, s, screenW, screenH);

    // Behind ImGui's own windows, so the existing interface stays on top while
    // the two coexist, but still over the 3D scene.
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    if (!dl) return;

    // Level 5 draws ImGui's own font atlas through this same call, at a fixed
    // place. It is the one texture ImGui is certain to have uploaded, so it
    // separates two things that look identical from outside: whether AddImage
    // works on this draw list at all, and whether the descriptor sets this
    // renderer uploads are good. If the glyph sheet appears, the call is fine
    // and the textures are not.
    if (widgetDumpLevel() >= 5) {
        dl->AddImage(ImGui::GetIO().Fonts->TexRef, ImVec2(40.0f, 40.0f),
                     ImVec2(440.0f, 440.0f));
    }

    // A texture is put on what is under it as its blend mode says, all else over it.
    struct BlendGuard {
        ImDrawList* dl;
        rendering::ImGuiBlend now = rendering::ImGuiBlend::Blend;
        void use(rendering::ImGuiBlend blend) {
            if (blend != now) rendering::setImGuiBlend(dl, blend);
            now = blend;
        }
        ~BlendGuard() { use(rendering::ImGuiBlend::Blend); }
    } blending{.dl = dl};
    const auto blendOf = [](const Widget& w) {
        if (w.kind != WidgetKind::Texture) return rendering::ImGuiBlend::Blend;
        switch (w.blend) {
            case TextureBlend::Disable: return rendering::ImGuiBlend::Opaque;
            case TextureBlend::AlphaKey: return rendering::ImGuiBlend::AlphaKey;
            case TextureBlend::Add: return rendering::ImGuiBlend::Add;
            case TextureBlend::Mod: return rendering::ImGuiBlend::Mod;
            default: return rendering::ImGuiBlend::Blend;
        }
    };
    for (size_t at = 0; at < order.size(); ++at) {
        const Widget* w = order[at];
        // A title region draws nothing; it is only where the frame is held.
        if (w->isTitleRegion) continue;
        blending.use(blendOf(*w));
        // A tooltip's line font strings hold its lines for the interface to
        // read and write; the tooltip draws those lines itself (see
        // ui/tooltip_line_strings.hpp), so drawn here as well each line would
        // be on screen twice.
        if (w->tooltipLineOwner != 0) continue;
        // A region in a layer its frame has disabled is not drawn.
        if ((w->kind == WidgetKind::Texture || w->kind == WidgetKind::FontString) && w->parent) {
            const Widget* owner = tree.get(w->parent);
            if (owner && (owner->drawLayersOff >> static_cast<unsigned>(w->layer)) & 1u) continue;
        }
        // Anything inside a scroll frame is bounded by it. Without this a
        // scroll child taller than its window draws over everything above and
        // below, which is not a window onto it at all.
        bool clipped = false;
        if (w->clipTo != 0) {
            if (const Widget* clip = tree.get(w->clipTo)) {
                // A clip that does not overlap what it is clipping removes it
                // from the screen entirely, and leaves no other trace: the
                // frame is shown, sized, positioned and simply not there.
                //
                // Every NPC dialog puts its text inside a scroll frame and the
                // vendor does not, which is the one thing the blank ones share.
                // Said once per clipping frame so a real mismatch names itself
                // instead of being inferred from what is missing.
                // Sideways only, or on both axes at once.
                //
                // A miss on the vertical alone is ordinary and is the whole
                // point of a scroll frame: the child is taller than its window
                // and the part above or below is meant to be out of sight until
                // it is scrolled to. Reporting that called every scrolled list
                // in the interface a fault - a macro button eighty pixels below
                // its own window, sitting exactly where it belongs. A
                // diagnostic that fires on correct behaviour is worse than none,
                // because the next real one is read as more of the same.
                //
                // Nothing scrolls back into view from beside its window, so a
                // horizontal miss is always wrong.
                const bool overlapsX =
                    w->left < clip->left + clip->rectW &&
                    w->left + w->rectW > clip->left;
                const bool overlapsY =
                    w->bottom < clip->bottom + clip->rectH &&
                    w->bottom + w->rectH > clip->bottom;
                if (!overlapsX && w->visible && w->rectW > 0.0f && w->rectH > 0.0f) {
                    static std::set<uint32_t> saidClipped;
                    if (saidClipped.insert(w->clipTo).second) {
                        LOG_WARNING(
                            "Clip: '", w->name.empty() ? "(unnamed)" : w->name,
                            "' at (", w->left, ",", w->bottom, " ", w->rectW,
                            "x", w->rectH, ") is entirely outside '",
                            clip->name.empty() ? "(unnamed)" : clip->name,
                            "' at (", clip->left, ",", clip->bottom, " ",
                            clip->rectW, "x", clip->rectH,
                            ")", overlapsY ? " - off to the side of its own "
                                             "window, which nothing scrolls back"
                                           : " - outside it on both axes",
                            "; it is shown and clipped away");
                    }
                }
                dl->PushClipRect(ImVec2(clip->left * s,
                                        screenH - (clip->bottom + clip->rectH) * s),
                                 ImVec2((clip->left + clip->rectW) * s,
                                        screenH - clip->bottom * s), true);
                clipped = true;
            }
        }
        struct ClipGuard {
            ImDrawList* dl; bool on;
            ~ClipGuard() { if (on) dl->PopClipRect(); }
        } clipGuard{.dl = dl, .on = clipped};

        // WoW measures from the bottom-left and upward; the screen measures from
        // the top-left and downward. Flip here, at the one place it matters, so
        // every anchor rule upstream reads the way Blizzard documents it.
        // A rect that is not finite, or larger than any screen, is not drawn.
        //
        // ImGui takes these straight into vertex positions, and a triangle
        // with an infinity or a NaN in it is one the rasteriser can chew on
        // until the driver's watchdog resets the device - which surfaces as
        // several seconds inside endFrame and then VK_ERROR_DEVICE_LOST, with
        // nothing to say which frame did it. Named once so there is.
        {
            const float vals[4] = {w->left, w->bottom, w->rectW, w->rectH};
            bool sane = true;
            for (float v : vals) {
                if (!std::isfinite(v) || std::fabs(v) > 1.0e6f) { sane = false; break; }
            }
            if (!sane) {
                static std::set<uint32_t> reported;
                if (reported.insert(w->id).second) {
                    LOG_WARNING("Not drawing '",
                                w->name.empty() ? "(unnamed)" : w->name.c_str(),
                                "': its rect is (", w->left, ", ", w->bottom, " ",
                                w->rectW, "x", w->rectH,
                                ") - a value like that reaches the rasteriser as "
                                "geometry it may never finish");
                }
                continue;
            }
        }

        float x0 = w->left * s;
        float y0 = screenH - (w->bottom + w->rectH) * s;
        float x1 = (w->left + w->rectW) * s;
        float y1 = screenH - w->bottom * s;
        // Sized by what animations play on it and on what it is in, each about
        // its own origin.
        float animSize = 1.0f;
        for (const Widget* a = w; a; a = a->parent ? tree.get(a->parent) : nullptr) {
            if (a->animScaleX == 1.0f && a->animScaleY == 1.0f) continue;
            const float px = (a->left + a->animScaleFx * a->rectW + a->animScaleOx) * s;
            const float py = screenH - (a->bottom + a->animScaleFy * a->rectH + a->animScaleOy) * s;
            x0 = px + (x0 - px) * a->animScaleX;
            x1 = px + (x1 - px) * a->animScaleX;
            y0 = py + (y0 - py) * a->animScaleY;
            y1 = py + (y1 - py) * a->animScaleY;
            animSize *= a->animScaleY;
        }

        // Pixels per unit for what is drawn *inside* this widget: the
        // interface's scale, and the frame's own scale on top of it.
        //
        // The rect above already carries the frame's scale - left and rectW
        // come out of a layout that multiplied by it - so anything else
        // measured in the frame's own units has to be scaled the same way or
        // it is drawn to a different ruler than the box it is drawn in. A font
        // height is exactly that, and it was being scaled by the interface
        // alone.
        //
        // The world map is where it shows. Its quest pane is at 0.9, so every
        // label in it was drawn a ninth too large for a box a ninth too small,
        // wrapped to more lines than the sizing pass had counted, and - a font
        // string is centred in its box - was lifted clear of that box and over
        // the heading above it. The quest title sat on its own objectives and
        // "Description" sat on its own first line.
        const float ws = s * (w->effScale > 0.0f ? w->effScale : 1.0f) * animSize;

        if (w->kind == WidgetKind::Frame) {
            // Whatever the client rendered for it, under its own regions -
            // a model frame is a window onto a scene and the art around it
            // belongs on top.
            // Over the frame's own backdrop.
            const auto drawModel = [&] {
                if (w->externalTexture == 0) return;
                float tint[4] = {w->color[0], w->color[1], w->color[2], w->color[3]};
                if (w->externalPremultiplied) {
                    rendering::setImGuiBlend(dl, rendering::ImGuiBlend::Premultiplied);
                    for (int i = 0; i < 3; ++i) tint[i] *= w->color[3] * w->drawAlpha;
                }
                // NOLINTNEXTLINE(performance-no-int-to-ptr) - the widget holds
                // the handle as an integer and ImTextureID is a pointer, so
                // the cast is the API boundary rather than a choice.
                dl->AddImage(reinterpret_cast<ImTextureID>(
                                 reinterpret_cast<VkDescriptorSet>(w->externalTexture)),
                             ImVec2(x0 - w->modelPad * s, y0 - w->modelPad * s),
                             ImVec2(x1 + w->modelPad * s, y1 + w->modelPad * s),
                             ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                             packColor(tint, w->drawAlpha));
                if (w->externalPremultiplied) rendering::setImGuiBlend(dl, rendering::ImGuiBlend::Blend);
            };
            if (!w->hasBackdrop) drawModel();
            // A tooltip's rows, counted once: the box below is drawn to hold
            // them and the text further down is laid out by them.
            //
            // Not read back from Widget::lines, which sizeTooltipWidget fills
            // during the layout stage. FrameXML adds to this tooltip after
            // that - the micro button's carries a latency and a framerate
            // appended every frame - so by the time it is drawn there are
            // lines the sizing pass never saw, each still carrying the
            // default of one row. A paragraph wrapping to four advanced by
            // one, the next block landed in the middle of it, and the box was
            // drawn for the two lines the sizing pass did see while the other
            // four spilled out of the bottom onto the action bar.
            const bool isGameTooltip = w->isTooltip &&
                                       w->objectType == "GameTooltip" &&
                                       !w->tooltipLines.empty();
            ImFont* tipFont = nullptr;
            float tipGap = 0.0f, tipPad = 0.0f, tipHeight = 0.0f;
            std::vector<int> tipRows;
            const auto tipLineSize = [&](size_t i) {
                const float own = w->tooltipLines[i].size;
                return (own > 0.0f ? own : interfaceFontSize(w->fontHeight)) * ws;
            };
            const auto tipWrap = [&](size_t i) {
                const auto& line = w->tooltipLines[i];
                return !line.wrap && line.wrapAt <= 0.0f ? 0.0f
                       : (line.wrapAt > 0.0f ? line.wrapAt : w->tooltipWrapWidth) * ws;
            };
            if (isGameTooltip) {
                tipFont = interfaceFaceOrDefault(w->fontFace);
                tipGap = tooltip_layout::kGap * ws;
                tipPad = tooltip_layout::kPad * ws;
                tipRows.reserve(w->tooltipLines.size());
                for (size_t i = 0; i < w->tooltipLines.size(); ++i) {
                    const auto& line = w->tooltipLines[i];
                    // As many rows as the sizing pass counted, breaks and
                    // all; only a wrapping line is re-counted at this width.
                    int n = std::max(line.lines, 1);
                    if (tipWrap(i) > 0.0f && tipFont) {
                        const auto broken = wrapText(
                            parseMarkup(line.left, pictureUnits(tipLineSize(i), w->effScale)), tipWrap(i), false,
                            [&](const std::string& piece) {
                                return tipFont->CalcTextSizeA(tipLineSize(i), FLT_MAX, 0.0f, piece.c_str()).x;
                            });
                        n = std::max(static_cast<int>(broken.empty() ? 1 : broken.size()), line.lines);
                    }
                    tipRows.push_back(n);
                    if (!line.leftVisible()) continue;
                    if (tipHeight > 0.0f) tipHeight += tipGap;
                    tipHeight += tipLineSize(i) * static_cast<float>(n);
                }
                tipHeight += tipPad * 2.0f;
            }

            // The box, grown to hold them and then moved up until it fits.
            //
            // Grown rather than corrected in the rect, because the rect is
            // what everything else measured against this frame has already
            // been placed from. Moved because the micro button sits on the
            // bottom edge of the screen and its tooltip is anchored to it: no
            // amount of getting the height right stops a frame anchored there
            // from reaching past the bottom, it only changes how far past.
            //
            // This is the last word on where the tooltip is drawn, on purpose.
            // The sizing pass, the anchor solve and the clamp all have a say
            // in the rect and between them they kept producing one that ran
            // off the screen; whatever they decide, what gets painted is on
            // screen.
            float boxY0 = y0;
            float boxY1 = y1;
            if (isGameTooltip) {
                if (tipHeight > boxY1 - boxY0) boxY1 = boxY0 + tipHeight;
                if (boxY1 > screenH) {
                    const float lift = std::min(boxY1 - screenH, boxY0);
                    boxY0 -= lift;
                    boxY1 -= lift;
                }
            }

            // With the frame's own scale in it: a backdrop's insets and edge
            // size are in the frame's units, the same as a font height, and a
            // scaled frame's border is drawn to the same ruler as its rect.
            if (const auto part = tree.drawPart(at); part != DrawPart::Own) {
                drawBackdrop(dl, *w, part, ws, x0, boxY0, x1, boxY1);
                continue;
            }
            if (w->hasBackdrop) drawModel();
            if (w->isStatusBar) drawStatusBar(dl, *w, x0, y0, x1, y1);
            if (w->isSlider) drawSlider(dl, *w, x0, y0, x1, y1);
            if (w->isCooldown) drawCooldown(dl, *w, x0, y0, x1, y1);
            if (w->isMovieFrame) drawMovie(dl, *w, x0, y0, x1, y1);
            if (w->isQuestAreas && questAreaDrawer_) questAreaDrawer_(dl);
            if (w->isMinimap && minimapDrawer_) minimapDrawer_(dl);
            // A tooltip reads downward from the top, which is the other way
            // round from chat.
            if (isGameTooltip) {
                ImFont* font = tipFont;
                const float pad = tipPad;
                float y = boxY0 + pad;
                for (size_t i = 0; i < w->tooltipLines.size(); ++i) {
                    const auto& line = w->tooltipLines[i];
                    const float size = tipLineSize(i);
                    float lc[4] = {line.lc[0], line.lc[1], line.lc[2], line.lc[3]};
                    float textX = x0 + pad;
                    if (!line.icon.empty()) textX += size + tooltip_layout::kTextureGap * screenW;
                    // A side whose font string was hidden keeps its row
                    // and shows nothing, as a hidden region does.
                    if (line.leftVisible()) {
                        drawMarkupText(dl, font, size, w->effScale, ImVec2(textX, y),
                                       packColor(lc, w->drawAlpha), w->drawAlpha, line.left, tipWrap(i));
                    }
                    if (!line.right.empty() && line.rightVisible()) {
                        float rc[4] = {line.rc[0], line.rc[1], line.rc[2], line.rc[3]};
                        const float rw = markupWidth(line.right, pictureUnits(size, w->effScale), [&](const std::string& piece) {
                            return font->CalcTextSizeA(size, FLT_MAX, 0.0f, piece.c_str()).x;
                        });
                        drawMarkupText(dl, font, size, w->effScale, ImVec2(x1 - pad - rw, y),
                                       packColor(rc, w->drawAlpha), w->drawAlpha, line.right);
                    }
                    if (!line.leftVisible()) continue;
                    y += size * static_cast<float>(i < tipRows.size() ? tipRows[i] : 1) + tipGap;
                }
            }

            // Chat and its kind: the newest line sits at the bottom and the
            // older ones stack upward, as many as the frame is tall enough to
            // hold. Scrolling moves the window back through the history
            // rather than moving the lines.
            if (w->isMessageFrame && !w->messages.empty()) {
                ImFont* font = interfaceFaceOrDefault(w->fontFace);
                const float size = interfaceFontSize(w->fontHeight) * ws;
                // Font strings on each other, the font's spacing between them
                // (0x00969fa0, 0x00968790).
                const float lineH = size + w->lineSpacing * ws + w->messagePadding * ws;
                // A chat line is wrapped to the frame, not run off the end of
                // it. Every other label in the interface has wrapped for as
                // long as there has been a wrapper; this surface drew each
                // message as one unbroken line, so anything longer than the
                // window simply left it.
                const float wrapW = (x1 - x0) > size ? (x1 - x0) : 0.0f;
                auto lineCount = [&](const std::string& text) {
                    if (wrapW <= 0.0f) return size_t{1};
                    const auto lines = wrapText(
                        parseMarkup(text, pictureUnits(size, w->effScale)), wrapW, w->nonSpaceWrap,
                        [&](const std::string& piece) {
                            return font->CalcTextSizeA(size, FLT_MAX, 0.0f,
                                                       piece.c_str()).x;
                        }, (w->indentedWordWrap ? kIndentedWrapPixels : 0.0f));
                    return lines.empty() ? size_t{1} : lines.size();
                };
                // With insertMode TOP the newest line is the frame's uppermost and the
                // older hang below it, with BOTTOM the lowest and they stand upon it
                // (0x00969fa0: +0x344; 0x00968790: +0x2dc). A list with TOP has its
                // newest in front, the other at its end. UIErrorsFrame asks for TOP: a
                // lone "Nicht genug Mana" is on the first of its 60 units.
                const bool topDown = w->messagesInsertTop;
                const int count = static_cast<int>(w->messages.size());
                // Every message's lines, measured again only where the width
                // moved; a message that came in while the frame was scrolled
                // back moves the view back by its lines past the first.
                int totalLines = 0;
                for (const auto& m : w->messages) {
                    if (m.rowsWidth != wrapW) {
                        m.rows = static_cast<int>(lineCount(m.text));
                        m.rowsWidth = wrapW;
                    }
                    if (m.scrollCredit) {
                        m.scrollCredit = false;
                        if (w->messageScroll > 0) w->messageScroll += m.rows - 1;
                    }
                    totalLines += m.rows;
                }
                w->messageLinesTotal = totalLines;
                // The lines of a plain MessageFrame are counted from its top: its lowest
                // is the last that fits whole.
                const float lowest = w->objectType == "MessageFrame"
                                         ? y0 + (std::max(std::floor((y1 - y0) / lineH + 1e-3f), 1.0f) - 1.0f) * lineH
                                         : y1 - lineH;
                float y = topDown ? y0 : lowest;
                int painted = 0;
                int paintedLines = 0;
                // Scrolled back by display lines (the client's ring holds the
                // wrapped lines): those at the newest end are passed over, a
                // message only partly passed over showing the lines away from it.
                int skipLines = std::max(w->messageScroll, 0);
                for (int k = 0; k < count && (topDown ? y < y1 : y >= y0); ++k) {
                    const int i = topDown ? k : count - 1 - k;
                    const auto& m = w->messages[static_cast<size_t>(i)];
                    int passedOver = 0;
                    if (skipLines > 0) {
                        if (skipLines >= m.rows) {
                            skipLines -= m.rows;
                            continue;
                        }
                        passedOver = skipLines;
                        skipLines = 0;
                    }
                    // A line whose time is up is still in the history - it
                    // comes back when the frame is scrolled - but it takes no
                    // room on screen, so the ones still lit pack together.
                    if (m.color[3] <= 0.0f) continue;
                    float rgba[4] = {m.color[0], m.color[1], m.color[2], m.color[3]};
                    // Through the markup parser, not straight to AddText.
                    //
                    // A chat line is the densest markup the interface produces:
                    // "|cff9d9d9d|Hitem:3299|h[Fractured Canine]|h|r" is one
                    // item link with a colour around it, and drawn raw that is
                    // what appeared on screen - every escape, every bar, in the
                    // middle of the sentence. It is also where the links are,
                    // so this is what files their rects and makes a click on
                    // one land somewhere.
                    // A wrapped message occupies several lines and grows
                    // upward, because the newest sits at the bottom: the block
                    // starts as many lines above the cursor as it needs, and
                    // the cursor then moves past all of them.
                    const size_t rows = static_cast<size_t>(std::max(m.rows, 1));
                    const size_t shownRows = rows - static_cast<size_t>(passedOver);
                    const float top = topDown ? y - static_cast<float>(passedOver) * lineH
                                              : y - static_cast<float>(shownRows - 1) * lineH;
                    // Top-down the block grows downward instead, and one that
                    // would run out of the bottom stops the same way - unless it
                    // is the first, which the original shows regardless.
                    if (topDown && painted > 0 &&
                        y + static_cast<float>(shownRows) * lineH > y1 + 0.5f) break;
                    // A message that does not fit whole is not drawn at all.
                    //
                    // The loop's own bound only knows where the *last* row of
                    // the next message goes, and a wrapped one is drawn from as
                    // many lines above that as it needs - so a two-row line
                    // arriving at the top of the window put its first row above
                    // the window, through the tabs and whatever else sat there.
                    // "Total time played: 1 day, 4 hours, 23 minutes" is two
                    // rows and is the first thing said on every login.
                    //
                    // Stopping rather than skipping: these are drawn newest
                    // first and upward, so the next one back starts higher
                    // still and nothing after this can fit either.
                    if (!topDown && top < y0) break;
                    // Under the line, the same single offset copy a font
                    // string draws. ChatFontNormal declares one; this surface
                    // ignored it, which is what left chat pale over bright
                    // ground. No link rects filed for it - the pass above owns
                    // those, and filing them twice would double every click.
                    //
                    // Both from the same whole pixel, the offset whole too and
                    // at least one: ImGui truncates a text position, so a
                    // fraction-of-a-pixel offset (the 1,-1 under a UI scale
                    // below one) landed the shadow in the text's own row on
                    // some lines and a row lower on others, by where each
                    // line's top fell - every other line looked unshadowed.
                    const auto shadowPx = [](float v) {
                        const float r = std::round(v);
                        return (v != 0.0f && r == 0.0f) ? std::copysign(1.0f, v) : r;
                    };
                    const float bx = std::floor(x0);
                    const float by = std::floor(top);
                    // The lines scrolled past are outside the frame: cut there.
                    if (passedOver > 0) dl->PushClipRect(ImVec2(x0, y0), ImVec2(x1, y1), true);
                    if (w->hasShadow) {
                        // Fading with its line, not left behind it.
                        drawMarkupText(dl, font, size, w->effScale,
                                       ImVec2(bx + shadowPx(w->shadowX * s), by - shadowPx(w->shadowY * s)),
                                       shadowColor(*w, rgba[3]),
                                       w->drawAlpha, m.text, wrapW, w->nonSpaceWrap,
                                       w->justifyH.c_str(), true, nullptr, 0,
                                       (w->indentedWordWrap ? kIndentedWrapPixels : 0.0f), lineH - size);
                    }
                    // Justified the way the frame's own font instance says,
                    // inside the frame's width - each line of a message on its
                    // own, as the original lays them out (a line is a font
                    // string as wide as the frame). Passing no justify here
                    // started every line at the left edge, which UIErrorsFrame
                    // (justifyH="CENTER", 512 wide, top middle) shows as
                    // errors that are centred only when they are long.
                    // ChatFrameTemplate declares LEFT, so chat is unchanged.
                    drawMarkupText(dl, font, size, w->effScale, ImVec2(bx, by),
                                   packColor(rgba, w->drawAlpha), w->drawAlpha * rgba[3], m.text,
                                   wrapW, w->nonSpaceWrap, w->justifyH.c_str(), false, &tree, w->id,
                                   (w->indentedWordWrap ? kIndentedWrapPixels : 0.0f), lineH - size);
                    if (passedOver > 0) dl->PopClipRect();
                    y += lineH * static_cast<float>(shownRows) * (topDown ? 1.0f : -1.0f);
                    ++painted;
                    paintedLines += static_cast<int>(shownRows);
                }
                // A window holding lines and painting none of them.
                //
                // Reported as no visible text at all in the chat window, and
                // every way of asking from outside says it is fine: the frame
                // is shown, sized, in the draw order, its lines are there and
                // lit. The harness agrees, because the harness never draws.
                // This is the one place that knows the difference, so it is the
                // one place that can say which of the reasons it was.
                //
                // Once per frame per session - it means nothing is on screen,
                // so it cannot be noisy for long.
                // In display lines, the unit PageUp and GetNumLinesDisplayed
                // count in (0x009736a0).
                w->messagesDisplayed = paintedLines;
                if (painted == 0) {
                    int lit = 0;
                    for (const auto& m : w->messages) {
                        if (m.color[3] > 0.0f) ++lit;
                    }
                    // A frame that fades its lines and has none left lit is
                    // doing its job, not failing at it - UIErrorsFrame holds
                    // errors for five seconds and is supposed to end up empty.
                    // The fault is lines that are lit and still not painted,
                    // or any line at all in a frame that never fades.
                    const bool fades = w->messageFading &&
                                       (w->messageDuration > 0.0f || w->messageFadeDuration > 0.0f);
                    const bool fadesAndHasFaded = fades && lit == 0;
                    static std::set<uint32_t> saidBlank;
                    if (!fadesAndHasFaded && saidBlank.insert(w->id).second) {
                        LOG_WARNING("'", w->name.empty() ? "(unnamed)" : w->name,
                                    "' holds ", w->messages.size(),
                                    " message(s), ", lit,
                                    " still lit, and painted none: box is (",
                                    x0, ",", y0, " to ", x1, ",", y1,
                                    "), line height ", lineH, ", scrolled back ",
                                    w->messageScroll,
                                    " - if the box has no height there is "
                                    "nowhere to draw, and if nothing is lit "
                                    "they have all faded");
                    }
                }
            }

            // A page of text held by the frame itself.
            //
            // ItemTextFrame's page is a SimpleHTML, and FrameXML fills it with
            // ItemTextPageText:SetText(body). The words were stored on the
            // widget and read back correctly, and nothing drew them: text is
            // painted for a FontString, and this is a Frame. So every letter,
            // book, sign and plaque opened to a blank page.
            //
            // Wrapped to the frame, like a message frame's lines and unlike a
            // font string's, because the page has a width and the text has to
            // live inside it. Top down, since a page is read from the top.
            if (w->isSimpleHtml) {
                // Said once per frame, because a blank page has been diagnosed
                // twice from the source and been wrong both times. Everything
                // this reports read correctly when asked from outside - the
                // text is stored, the font resolves, the box has a size - so
                // the one thing left to learn is what the renderer holds at the
                // moment it would paint.
                static std::set<uint32_t> saidHtml;
                if (saidHtml.insert(w->id).second) {
                    LOG_WARNING("SimpleHTML '",
                                w->name.empty() ? "(unnamed)" : w->name,
                                "': ", w->text.size(), " chars, box (", x0, ",",
                                y0, " to ", x1, ",", y1, "), font height ",
                                w->fontHeight, " scaled ",
                                interfaceFontSize(w->fontHeight) * s,
                                ", colour a=", w->color[3], " alpha=", w->drawAlpha,
                                ", visible=", w->visible ? 1 : 0);
                }
            }
            if (w->isSimpleHtml && looksLikeSimpleHtml(w->text)) {
                drawSimpleHtml(dl, tree, *w, ws, x0, y0, x1);
            } else if (w->isSimpleHtml && !w->text.empty()) {
                ImFont* font = interfaceFaceOrDefault(w->fontFace);
                const float size = interfaceFontSize(w->fontHeight) * ws;
                const float wrapW = (x1 - x0) > size ? (x1 - x0) : 0.0f;
                // The shadow under the words, the single offset copy a font
                // string draws, for the same reason it does.
                if (w->hasShadow) {
                    drawMarkupText(dl, font, size, w->effScale,
                                   ImVec2(x0 + w->shadowX * s, y0 - w->shadowY * s),
                                   shadowColor(*w, w->color[3]),
                                   w->drawAlpha, w->text, wrapW, false,
                                   w->justifyH.c_str(), true);
                }
                drawMarkupText(dl, font, size, w->effScale, ImVec2(x0, y0),
                               packColor(w->color, w->drawAlpha), w->drawAlpha * w->color[3], w->text,
                               wrapW, false, w->justifyH.c_str(), false,
                               &tree, w->id);
            }

            if (w->isEditBox) {
                // Its own text, drawn where a label would be, with a caret
                // while it has focus so it is clear which box is listening.
                ImFont* font = interfaceFaceOrDefault(w->fontFace);
                const float size = interfaceFontSize(w->fontHeight) * ws;
                const uint32_t col = packColor(w->color, w->drawAlpha);
                // Between the top and bottom insets rather than the whole
                // frame, so a box with art above its text does not sit high.
                const float boxTop = y0 + w->textInsetTop * s;
                const float boxBottom = y1 - w->textInsetBottom * s;
                // A multi-line box's lines from the top on (justifyV TOP,
                // 0x00965f20), any other's one line in the middle.
                const auto& starts = editBoxLines(*w);
                const float pitch = size + w->lineSpacing * ws;
                const float ty = w->editMultiLine ? boxTop : boxTop + ((boxBottom - boxTop) - size) * 0.5f;
                const float pad = w->textInsetLeft * s;
                // A password box draws a '*' for each byte it holds
                // (0x00966710: '*' over the text's length).
                const std::string masked = w->editPassword
                    ? std::string(w->editText.size(), '*') : std::string();
                const std::string& shown = w->editPassword ? masked : w->editText;
                // How far into its line a place in the text is drawn: measured
                // against what is drawn, not what is held - to the left of a
                // link is its display name.
                const auto across = [&](size_t line, size_t at) {
                    at = std::min(at, editBoxLineEnd(*w, shown, line));
                    if (!font || at <= starts[line]) return 0.0f;
                    const std::string upTo = strippedText(shown.substr(starts[line], at - starts[line]));
                    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, upTo.c_str()).x;
                };
                const auto lineTop = [&](size_t line) { return ty + static_cast<float>(line) * pitch; };
                // The highlighted run, under the words: Shift with the arrows,
                // Ctrl+A, the mouse, or HighlightText from the interface. Only
                // while the box has focus, which is the only time the run means
                // anything. Line by line (0x00965d70): from the run's start to
                // its line's end, whole lines, and to its end.
                if (w->editFocused && w->hasSelection && w->selEnd > w->selStart &&
                    font && w->selEnd <= w->editText.size()) {
                    const size_t first = editLineOf(starts, w->selStart), last = editLineOf(starts, w->selEnd);
                    for (size_t line = first; line <= last; ++line) {
                        const float sa = line == first ? across(line, w->selStart) : 0.0f;
                        const float sb = across(line, line == last ? w->selEnd : editBoxLineEnd(*w, shown, line));
                        if (sb <= sa) continue;
                        dl->AddRectFilled(ImVec2(x0 + pad + sa, lineTop(line)), ImVec2(x0 + pad + sb, lineTop(line) + size),
                                          IM_COL32(110, 140, 220, static_cast<int>(140.0f * w->drawAlpha)));
                    }
                }
                if (!w->editText.empty()) {
                    for (size_t line = 0; line < starts.size(); ++line) {
                        if (lineTop(line) + size < dl->GetClipRectMin().y || lineTop(line) > dl->GetClipRectMax().y)
                            continue;
                        const size_t end = editBoxLineEnd(*w, shown, line);
                        if (end <= starts[line]) continue;
                        const std::string text = (w->editPassword ? std::string() : editOpenColour(shown, starts[line])) +
                                                 shown.substr(starts[line], end - starts[line]);
                        // The shadow first, under the words, as a font string's
                        // is. ChatFontNormal declares one and every edit box in
                        // the interface inherits it.
                        if (w->hasShadow) {
                            drawMarkupText(dl, font, size, w->effScale,
                                           ImVec2(x0 + pad + w->shadowX * s,
                                                  lineTop(line) - w->shadowY * s),
                                           shadowColor(*w, w->color[3]),
                                           w->drawAlpha, text, 0.0f, false,
                                           nullptr, true);
                        }
                        // Through the markup parser like everything else:
                        // shift-clicking a link puts the whole
                        // "|Hitem:3299|h[Fractured Canine]|h" into the box.
                        drawMarkupText(dl, font, size, w->effScale, ImVec2(x0 + pad, lineTop(line)), col,
                                       w->drawAlpha * w->color[3], text);
                    }
                }
                if (w->editFocused && caretBlinkOn(*w)) {
                    const size_t at = std::min(w->cursorPos, shown.size());
                    const size_t line = editLineOf(starts, at);
                    const float cx = x0 + pad + across(line, at);
                    dl->AddLine(ImVec2(cx, lineTop(line)), ImVec2(cx, lineTop(line) + size), col);
                }
            }
            continue;
        }

        // Level 3 outlines every widget where it believes it is. If the
        // outlines appear and the art does not, the images are the problem; if
        // neither appears, the whole layer is being covered or discarded. That
        // is two possibilities told apart by looking, rather than inferred from
        // a screenshot.
        if (widgetDumpLevel() >= 3) {
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(255, 0, 255, 200));
        }
        // Level 4 paints every widget solid instead of drawing its art. An
        // outline can be missed against a busy scene and dark art can be
        // mistaken for nothing at all; a solid block either covers the bottom
        // of the screen or it does not, and that answers whether these pixels
        // are reached without anyone having to squint at a screenshot.
        if (widgetDumpLevel() >= 4) {
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1),
                              IM_COL32(255, 0, 255, 255));
            continue;
        }

        if (w->kind == WidgetKind::Texture &&
            w->colorRole != Widget::ColorRole::None) {
            // The colour picker's own art, which no file supplies: a wheel of
            // every hue and a bar of every brightness, both of them a function
            // of the colour the ColorSelect parent is holding rather than an
            // image of anything.
            const Widget* picker = tree.get(w->parent);
            if (!picker) continue;
            drawColorPicker(dl, tree, *w, *picker, screenH, x0, y0, x1, y1);
            continue;
        }

        if (w->kind == WidgetKind::Texture) {
            // A colour set with SetTexture(r,g,b) fills; a texture with no
            // file at all draws nothing. Treating the second as the first
            // painted every undecided region in the default white, which for a
            // full-width backdrop is a white slab across the screen.
            if (w->solidColor) {
                if (w->gradient) {
                    // The colour as the texture, times each corner's gradient.
                    auto corner = [&](int c) {
                        float rgba[4];
                        for (int i = 0; i < 4; ++i) rgba[i] = w->solid[i] * w->gradientColor[c][i];
                        return packColor(rgba, w->drawAlpha);
                    };
                    dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), corner(0), corner(2), corner(3),
                                                corner(1));
                    continue;
                }
                float rgba[4];
                for (int i = 0; i < 4; ++i) rgba[i] = w->solid[i] * w->color[i];
                dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), packColor(rgba, w->drawAlpha));
                continue;
            }
            // A texture the client renders into has no file and does not need
            // one, so the "nothing to draw" test has to come after that and not
            // before it. Ahead of it, the player's portrait was discarded every
            // frame: PlayerPortrait is declared in playerframe.xml with no file
            // because the picture is a character rendered offscreen, which is
            // exactly what an undecided texture looks like from here. The
            // paperdoll survived only because CharacterModelFrame is a Frame
            // rather than a Texture and takes a different branch.
            if (w->texturePath.empty() && w->externalTexture == 0) continue;
            VkDescriptorSet tex = VK_NULL_HANDLE;
            if (w->externalTexture != 0) {
                // Supplied by the client, and only valid for as long as it says
                // so - a portrait's render target is recreated when the window
                // resizes, and the widget is told each frame rather than
                // holding a handle of its own.
                // NOLINTNEXTLINE(performance-no-int-to-ptr) - as above, the
                // handle is stored as an integer and VkDescriptorSet is a
                // pointer.
                tex = reinterpret_cast<VkDescriptorSet>(w->externalTexture);
            } else {
                // Only what is already resident. Anything still queued draws on
                // a later frame rather than forcing an upload here.
                const VkDescriptorSet* set =
                    cachedTexture(w->texturePath, textureVariantOf(*w));
                if (!set || *set == kMissing) continue;
                tex = *set;
            }
            if (tex == VK_NULL_HANDLE) continue;
            // SetTexCoord is left/right/top/bottom in WoW's own order, and its
            // vertical sense already matches the image, so it passes through.
            //
            // Except for a texture the client supplied: those coordinates were
            // chosen for the file the interface believes is there, and this is
            // a whole image rendered in its place. Applying them cropped the
            // player's portrait to whichever quarter of the class-circle atlas
            // SetPortraitTexture had picked out.
            //
            // What those coordinates were doing, though, still has to happen.
            // MicroButtonPortrait crops 0.2-0.8 across to fit a square face
            // into an 18x25 slot; ignoring that and drawing the whole image
            // into the slot squeezed the character narrow. So a live texture
            // is cropped to the shape of the frame instead of to numbers meant
            // for another file - the same trim, decided from what is actually
            // being drawn. A square frame takes the whole image, which is every
            // portrait frame in the interface but this one.
            const bool live = (w->externalTexture != 0);
            ImVec2 uv0 = live ? ImVec2(0.0f, 0.0f)
                              : ImVec2(w->texCoord[0], w->texCoord[2]);
            ImVec2 uv1 = live ? ImVec2(1.0f, 1.0f)
                              : ImVec2(w->texCoord[1], w->texCoord[3]);
            if (live) {
                const float rectW = x1 - x0;
                const float rectH = y1 - y0;
                if (rectW > 0.0f && rectH > 0.0f) {
                    const float aspect = rectW / rectH;
                    // Half-extents about the middle of a square source.
                    const float halfU = aspect > 1.0f ? 0.5f : 0.5f * aspect;
                    const float halfV = aspect > 1.0f ? 0.5f / aspect : 0.5f;
                    uv0 = ImVec2(0.5f - halfU, 0.5f - halfV);
                    uv1 = ImVec2(0.5f + halfU, 0.5f + halfV);
                }
            }
            // SetHorizTile / SetVertTile (0x004847a0): every coordinate across
            // that is not 0 becomes the region's size in interface units over
            // the image's in pixels, so the image repeats at its own size.
            if (!live && (w->horizTile || w->vertTile) && s > 0.0f) {
                float iw = 0.0f, ih = 0.0f;
                if (textureSize(w->texturePath, iw, ih)) {
                    if (w->horizTile && iw > 0.0f && x1 > x0) {
                        const float tu = ((x1 - x0) / s) / iw;
                        if (uv0.x != 0.0f) uv0.x = tu;
                        if (uv1.x != 0.0f) uv1.x = tu;
                    }
                    if (w->vertTile && ih > 0.0f && y1 > y0) {
                        const float tv = ((y1 - y0) / s) / ih;
                        if (uv0.y != 0.0f) uv0.y = tv;
                        if (uv1.y != 0.0f) uv1.y = tv;
                    }
                }
            }
            if (!live && w->gradient) {
                // SetGradient's colours, one per corner (0x00487b00), times the
                // texture's alpha; a desaturated texture keeps their alpha only.
                ImVec2 uvUL(uv0.x, uv0.y), uvLL(uv0.x, uv1.y), uvUR(uv1.x, uv0.y), uvLR(uv1.x, uv1.y);
                if (w->texCoordRotated) {
                    const float* q = w->texCoordQuad;
                    uvUL = ImVec2(q[0], q[1]);
                    uvLL = ImVec2(q[2], q[3]);
                    uvUR = ImVec2(q[4], q[5]);
                    uvLR = ImVec2(q[6], q[7]);
                }
                auto corner = [&](int c) {
                    float rgba[4] = {w->gradientColor[c][0], w->gradientColor[c][1], w->gradientColor[c][2],
                                     w->gradientColor[c][3]};
                    if (w->desaturated) rgba[0] = rgba[1] = rgba[2] = 1.0f;
                    return packColor(rgba, w->drawAlpha);
                };
                dl->PushTextureID(reinterpret_cast<ImTextureID>(tex));
                dl->PrimReserve(6, 4);
                const auto base = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
                dl->PrimWriteVtx(ImVec2(x0, y0), uvUL, corner(0));
                dl->PrimWriteVtx(ImVec2(x1, y0), uvUR, corner(2));
                dl->PrimWriteVtx(ImVec2(x1, y1), uvLR, corner(3));
                dl->PrimWriteVtx(ImVec2(x0, y1), uvLL, corner(1));
                dl->PrimWriteIdx(base);
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 1));
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 2));
                dl->PrimWriteIdx(base);
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 2));
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 3));
                dl->PopTextureID();
            } else if (!live && w->texCoordRotated) {
                // A UV per corner, so the art can sit in the frame at any
                // angle. WoW's order is upper-left, lower-left, upper-right,
                // lower-right; the quad wants them going round the rect.
                const float* q = w->texCoordQuad;
                dl->AddImageQuad(reinterpret_cast<ImTextureID>(tex),
                                 ImVec2(x0, y0), ImVec2(x1, y0),
                                 ImVec2(x1, y1), ImVec2(x0, y1),
                                 ImVec2(q[0], q[1]),   // upper-left
                                 ImVec2(q[4], q[5]),   // upper-right
                                 ImVec2(q[6], q[7]),   // lower-right
                                 ImVec2(q[2], q[3]),   // lower-left
                                 textureColor(*w));
            } else if ((live && w->isUnitPortrait &&
                        std::fabs((x1 - x0) - (y1 - y0)) <= 0.02f * (x1 - x0)) ||
                       (!live && w->portraitDisc)) {
                // A face, drawn as the disc the interface expects.
                //
                // Every portrait the interface draws is a circular image whose
                // corners are transparent, and the art around one is cut to
                // cover a circle and no more. A live render is a square, so
                // its corners land wherever that art is thin - the target
                // frame's lower left, where a corner of the model sat outside
                // the ring. Masked here rather than in the render, because the
                // same picture is drawn into square frames too: the character
                // sheet's paper doll and the inspect window are the same
                // model, and those are not circles.
                constexpr int kSegments = 48;
                const ImVec2 centre((x0 + x1) * 0.5f, (y0 + y1) * 0.5f);
                const float rx = (x1 - x0) * 0.5f;
                const float ry = (y1 - y0) * 0.5f;
                const ImU32 col = textureColor(*w);
                dl->PushTextureID(reinterpret_cast<ImTextureID>(tex));
                dl->PrimReserve(kSegments * 3, kSegments + 1);
                const unsigned int base = dl->_VtxCurrentIdx;
                dl->PrimWriteVtx(centre,
                                 ImVec2((uv0.x + uv1.x) * 0.5f, (uv0.y + uv1.y) * 0.5f),
                                 col);
                for (int i = 0; i < kSegments; ++i) {
                    const float a = static_cast<float>(i) / kSegments * 6.2831853f;
                    const float cs = std::cos(a);
                    const float sn = std::sin(a);
                    dl->PrimWriteVtx(
                        ImVec2(centre.x + cs * rx, centre.y + sn * ry),
                        ImVec2(uv0.x + (0.5f + 0.5f * cs) * (uv1.x - uv0.x),
                               uv0.y + (0.5f + 0.5f * sn) * (uv1.y - uv0.y)),
                        col);
                }
                for (int i = 0; i < kSegments; ++i) {
                    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base));
                    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 1 + i));
                    dl->PrimWriteIdx(
                        static_cast<ImDrawIdx>(base + 1 + ((i + 1) % kSegments)));
                }
                dl->PopTextureID();
            } else if (const Widget* turner = rotationOwner(tree, *w)) {
                // Turned by a playing Rotation, its own or its frame's, about
                // that one's origin (screen y runs down, so the angle flips).
                const float tx0 = turner->left * s;
                const float ty1 = screenH - turner->bottom * s;
                const float px = tx0 + turner->animOriginFx * turner->rectW * s + turner->animOriginX * s;
                const float py = ty1 - turner->animOriginFy * turner->rectH * s - turner->animOriginY * s;
                const float cs = std::cos(-turner->animRadians), sn = std::sin(-turner->animRadians);
                auto turn = [&](float x, float y) {
                    const float dx = x - px, dy = y - py;
                    return ImVec2(px + dx * cs - dy * sn, py + dx * sn + dy * cs);
                };
                dl->AddImageQuad(reinterpret_cast<ImTextureID>(tex),
                                 turn(x0, y0), turn(x1, y0), turn(x1, y1), turn(x0, y1),
                                 ImVec2(uv0.x, uv0.y), ImVec2(uv1.x, uv0.y),
                                 ImVec2(uv1.x, uv1.y), ImVec2(uv0.x, uv1.y),
                                 textureColor(*w));
            } else {
                dl->AddImage(reinterpret_cast<ImTextureID>(tex),
                             ImVec2(x0, y0), ImVec2(x1, y1), uv0, uv1,
                             textureColor(*w));
            }
        } else if (w->kind == WidgetKind::FontString) {
            // Font objects carry a height, and honouring it is most of what
            // makes a label look right - a heading and a footnote are the same
            // words at different sizes. The atlas holds one face, so this scales
            // it rather than swapping fonts; loading FRIZQT__ properly needs an
            // atlas rebuild, which cannot happen while a frame is being built.
            ImFont* font = interfaceFace(w->fontFace);
            // The interface's own default, not the client's: ImGui draws with
            // whatever was added first, and that is deliberately the built-in
            // face so this client's panels are left alone.
            if (!font) font = interfaceFace("frizqt__");
            if (!font) font = ImGui::GetFont();
            const float size = interfaceFontSize(w->fontHeight) * ws;
            // A label whose width came from its own text has nothing to wrap
            // to; one given a width by its XML or by two anchors wraps inside
            // it. Nothing wrapped before, so every label of the second kind
            // drew one line straight out of its own frame.
            // Wider than one glyph, not merely positive. A label whose rect
            // has not been laid out yet reports a box a fraction of a pixel
            // wide, and wrapping to that puts one word on every line and makes
            // the label a hundred lines tall - worse than the overflow this
            // exists to stop.
            const float boxWidth = x1 - x0;
            const float spacing = w->lineSpacing * ws;
            // Where its box is what it was given - not one its own text made -
            // the lines are broken at its sides, and as many of them shown as
            // its height has room for (0x00483a40).
            const bool boxed = !w->autoSized && boxWidth > size;
            const float wrapW = boxed && w->wordWrap ? boxWidth : 0.0f;
            const bool ownHeight = w->wrapsToWidth && !w->wrapsBetweenAnchors;
            const int most = boxed && !ownHeight && y1 - y0 > 0.0f ? linesThatFit(y1 - y0, size, spacing) : 0;
            // Held to its box when the box is what decides its width. A string
            // sized from its own text has no box to be held to and is left
            // alone; one given a width has been told how much room it gets, so
            // the part that does not fit is cut rather than drawn over the tag
            // sitting beside it.
            //
            // Across only, never down: a font string's declared height is the
            // line it sits on rather than a box drawn around the glyphs - the
            // quest log's is 10 for a 12-point line - so clipping vertically to
            // it would shave the descenders off every label in the interface.
            const bool clipToBox = !w->autoSized && boxWidth > 0.0f;
            if (clipToBox) {
                dl->PushClipRect(ImVec2(x0, y0 - size), ImVec2(x1, y1 + size), true);
            }
            struct ClipPop {
                ImDrawList* dl; bool on;
                ~ClipPop() { if (on) dl->PopClipRect(); }
            } clipPop{.dl = dl, .on = clipToBox};
            const float indent = w->indentedWordWrap ? kIndentedWrapPixels : 0.0f;
            if (boxed && (w->fittedFrom != w->text || w->fittedWidth != boxWidth || w->fittedSize != size ||
                          w->fittedLines != (w->wordWrap ? most : -most - 2) || w->fittedFace != w->fontFace ||
                          w->fittedNonSpace != w->nonSpaceWrap)) {
                w->fittedText = interfaceFittedText(w->text, font, size, boxWidth, w->wordWrap ? most : std::min(most, 1), w->wordWrap,
                                                    w->nonSpaceWrap, indent, w->effScale);
                w->fittedFrom = w->text;
                w->fittedWidth = boxWidth;
                w->fittedSize = size;
                w->fittedLines = w->wordWrap ? most : -most - 2;
                w->fittedFace = w->fontFace;
                w->fittedNonSpace = w->nonSpaceWrap;
            }
            const std::string& shown = boxed ? w->fittedText : w->text;
            ImVec2 extent = ImGui::CalcTextSize("");
            // Counted even when nothing wraps: |n is a line break at any
            // width, so a label with one in it is two lines tall whether or
            // not it is also being broken to fit. As wide as the widest of them, the
            // markup not counted and the pictures as wide as they are drawn.
            if (font) {
                const auto letters = [&](const std::string& piece) {
                    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, piece.c_str()).x;
                };
                const auto lines = wrapText(parseMarkup(shown, pictureUnits(size, w->effScale)), wrapW, w->nonSpaceWrap,
                                            letters, indent);
                extent.x = 0.0f;
                for (const auto& line : lines) {
                    float wide = 0.0f;
                    for (const TextRun& run : line) wide += run.texture.empty() ? letters(run.text) : run.texWidth;
                    extent.x = std::max(extent.x, wide);
                }
                w->wrappedLines = static_cast<int>(lines.size());
                if (wrapW > 0.0f) extent.x = wrapW;
                // Its lines, the last one among them though it be empty: a
                // string set at the bottom with a break at its end was a line
                // too low (the world map's dashes).
                extent.y = textHeight(std::max<size_t>(lines.size(), 1), size, spacing);
            } else {
                w->wrappedLines = 1;
            }
            // Against the box in pixels, not in interface units. rectW and
            // rectH are the widget's own units and extent comes back from a
            // font already scaled by s, so centring on the raw rect placed a
            // label off by half the difference between the two - around half
            // the box's width at this scale, which is most of the way out of it.
            // A held button moves its label. The offset is declared on the
            // button, and this is the label, so it comes from the parent - and
            // only while that parent is the frame being held.
            float pushX = 0.0f, pushY = 0.0f;
            // Pushed by the mouse or by SetButtonState (0x0096f4a0).
            if (const Widget* owner = tree.get(w->parent); owner && owner->enabled && owner->pushed) {
                pushX = owner->pushedTextOffsetX * s;
                // Down the screen for a negative y, as with the shadow:
                // the interface counts y upward and this draws downward.
                pushY = -owner->pushedTextOffsetY * s;
            }
            const float boxW = x1 - x0, boxH = y1 - y0;
            // One line too long even so - not a letter fits beside the dots - is
            // set from the box's left edge whatever the justification.
            const bool overflows = clipToBox && wrapW <= 0.0f && extent.x > boxW + 0.5f;
            // The gradient, for every copy of the words drawn below - the
            // outline and the shadow fade with them.
            struct GradientScope {
                WidgetRenderer& r;
                ~GradientScope() { r.gradientStart_ = -1; }
            } gradientScope{*this};
            gradientStart_ = alphaGradientOn(w->alphaGradientStart, w->alphaGradientLength) ? w->alphaGradientStart : -1;
            gradientLength_ = w->alphaGradientLength;
            float tx = x0;
            if (wrapW <= 0.0f && !overflows) {
                if (w->justifyH == "CENTER")     tx = x0 + (boxW - extent.x) * 0.5f;
                else if (w->justifyH == "RIGHT") tx = x1 - extent.x;
            }
            float ty = y0 + (boxH - extent.y) * 0.5f;
            // No vertical bit (SetJustifyV of a horizontal name, 'UNKNOWN')
            // is drawn from the top.
            if (w->justifyV == "TOP" || w->justifyV == "UNKNOWN") ty = y0;
            else if (w->justifyV == "BOTTOM") ty = y1 - extent.y;
            tx += pushX;
            ty += pushY;
            // A button's label takes its colour from the button's state. The
            // colour lives on the parent because that is where the template
            // declares it; only the colour changes, never the size, or a label
            // would jump about as the cursor crossed it.
            float textColor[4] = {w->color[0], w->color[1], w->color[2], w->color[3]};
            if (const Widget* owner = tree.get(w->parent); owner && (w->fontOwn & font_follow::kColor) == 0) {
                const float* state = nullptr;
                if (!owner->enabled && owner->hasDisabledColor) state = owner->disabledColor;
                else if (owner->enabled && owner->hasHighlightColor && owner->id == tree.hoveredWidget())
                    state = owner->highlightColor;
                for (int i = 0; state && i < 4; ++i) textColor[i] = i < 3 ? state[i] : state[i] * w->color[3];
            }
            const float textAlpha = w->drawAlpha * textColor[3];
            // An outline is drawn as the same glyphs in black around the text.
            // ImGui has no outlined draw, and offsetting a few copies is what
            // the effect amounts to at these sizes - it is what keeps a
            // nameplate legible against whatever is behind it.
            if (w->fontOutline.find("OUTLINE") != std::string::npos) {
                const float d = w->fontOutline.find("THICKOUTLINE") != std::string::npos ? 2.0f : 1.0f;
                const uint32_t shadow = IM_COL32(0, 0, 0,
                    static_cast<int>(std::clamp(textAlpha, 0.0f, 1.0f) * 255.0f));
                const ImVec2 around[8] = {
                    {-d, 0}, {d, 0}, {0, -d}, {0, d},
                    {-d, -d}, {d, -d}, {-d, d}, {d, d},
                };
                for (const ImVec2& o : around) {
                    // Through the same wrap as the text itself. Drawn straight
                    // it was one long line behind a wrapped label - a second
                    // copy of the words in a darker shade, out of line with
                    // the ones on top of it.
                    drawMarkupText(dl, font, size, w->effScale, ImVec2(tx + o.x, ty + o.y),
                                   shadow, textAlpha, shown, wrapW,
                                   w->nonSpaceWrap, w->justifyH.c_str(), true,
                                   nullptr, 0, indent, spacing);
                }
            }
            // The shadow sits under the text and over the outline: it is a
            // single offset copy rather than a ring, and the offset is in
            // interface units like everything the font object states, so it
            // scales with the rest.
            if (w->hasShadow) {
                drawMarkupText(dl, font, size, w->effScale,
                               ImVec2(tx + w->shadowX * s, ty - w->shadowY * s),
                               shadowColor(*w, textColor[3]),
                               textAlpha, shown, wrapW, w->nonSpaceWrap,
                               w->justifyH.c_str(), true, nullptr, 0, indent, spacing);
            }
            drawMarkupText(dl, font, size, w->effScale, ImVec2(tx, ty),
                           packColor(textColor, w->drawAlpha), textAlpha, shown,
                           wrapW, w->nonSpaceWrap, w->justifyH.c_str(), false,
                           &tree, w->id, indent, spacing);
        }
    }
}

} // namespace ui
} // namespace wowee
