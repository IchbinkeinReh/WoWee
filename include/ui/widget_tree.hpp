#pragma once

// A retained widget tree with WoW's anchor layout.
//
// This is the thing the addon API was missing. CreateFrame answered, events
// dispatched, and CreateTexture handed back a table whose every method was a
// no-op - so an addon could compute and react but could not put a pixel on the
// screen. The API looked supported and nothing drew.
//
// The same tree is what FrameXML targets, because FrameXML is only Lua and XML
// over a widget system. Building it once serves both: addons that draw, and a
// route to running the original interface rather than imitating it.
//
// Deliberately free of Vulkan and ImGui so the layout rules can be tested
// without a device. Rendering lives in widget_renderer.
//
// Coordinates follow WoW, not the screen: the origin is the BOTTOM-left and y
// grows upward. Converting at the point of drawing keeps every anchor rule here
// readable against Blizzard's own documentation, rather than mirrored.

#include <functional>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/platform.hpp"
#include "rendering/minimap_zoom.hpp"
#include "ui/texture_blend.hpp"
#include "ui/button_art.hpp"
#include "ui/cooldown_sweep.hpp"
#include "ui/edit_history.hpp"
#include "ui/simple_html.hpp"

namespace wowee {
namespace ui {

/// Where within a rect a point sits. Fractions of width and height, with y
/// measured from the bottom: BOTTOMLEFT is (0,0) and TOPRIGHT is (1,1).
struct AnchorPoint {
    float fx = 0.0f;
    float fy = 0.0f;
};

/// Resolve a WoW point name. Unknown names resolve to CENTER, which is what an
/// unanchored frame falls back to anyway.
AnchorPoint resolveAnchorPoint(const std::string& name);


enum class WidgetKind : uint8_t { Frame, Texture, FontString };

/// Which of a button's several textures a region is, if any. A button carries
/// art for each state and shows one of them; without knowing which is which,
/// all of them draw at once and the button wears its disabled art over its
/// normal art with the highlight permanently on top.
enum class ButtonArt : uint8_t { None, Normal, Pushed, Highlight, Disabled,
                                 Checked, DisabledChecked };

/// Blizzard's five layers within a frame, drawn in this order.
enum class DrawLayer : uint8_t { Background, Border, Artwork, Overlay, Highlight };
DrawLayer parseDrawLayer(const std::string& name);

/// Frame strata, drawn in this order. Everything in a higher stratum draws over
/// everything in a lower one regardless of level.
enum class FrameStrata : uint8_t {
    World, Background, Low, Medium, High, Dialog,
    Fullscreen, FullscreenDialog, Tooltip
};
FrameStrata parseStrata(const std::string& name);
/// The name parseStrata would accept back, for GetFrameStrata.
const char* strataName(FrameStrata strata);

struct Anchor {
    std::string point = "CENTER";
    uint32_t relativeTo = 0;      ///< Widget id; 0 means "my parent".
    std::string relativePoint = "CENTER";
    float x = 0.0f;
    float y = 0.0f;
};

/// Whether a region's anchors pin *opposite edges* on one axis, which is the
/// only arrangement that decides a size - a 0 and a 1, not any two fractions
/// that differ. `xAxis` selects which axis to ask about.
///
/// The layout's own solve applies the same rule to the constraints it has
/// already resolved. This answers the question earlier, from the anchors alone,
/// for the passes that must know a size before the solve runs. The two must
/// agree: an axis that reports a span here and is then solved some other way,
/// or the reverse, is a region sized twice or not at all.
bool anchorsSpanAxis(const std::vector<Anchor>& anchors, bool xAxis);

struct Widget;

/// How far left and right of the place its anchors give a font string without a
/// width its text reaches, of a text this wide: all of it right of a left edge,
/// left of a right one, half and half round a centre.
struct FontStringReach {
    float left = 0.0f, right = 0.0f;
};
FontStringReach fontStringReach(const std::vector<Anchor>& anchors, float textWidth);

/// A set of widget ids, one bit each, read back in ascending order.
///
/// What the per-frame passes keep instead of walking every widget. Of the
/// 28,000 widgets FrameXML builds a few hundred are on screen and fewer still
/// change in a given frame, and a Widget is a large struct - so a pass that
/// asks each one "did you change?" pays a cache miss per widget to hear "no"
/// almost every time. A bit per widget is 3.5KB for the whole tree.
///
/// Ascending order is why this is a bitmap and not a list: the passes that
/// read it fire scripts, and they fire them in widget id order, which is the
/// order the full walks always had. takeFrom also sees a bit set above where
/// it is reading, so a handler that changes a later widget has that widget
/// picked up in the same pass - again as the walk did.
class IdBits {
public:
    void set(uint32_t id) {
        const std::size_t word = id >> 6;
        if (word >= words_.size()) words_.resize(word + 1, 0);
        words_[word] |= uint64_t{1} << (id & 63);
    }
    void reset(uint32_t id) {
        const std::size_t word = id >> 6;
        if (word < words_.size()) words_[word] &= ~(uint64_t{1} << (id & 63));
    }
    void clear() { words_.clear(); }
    [[nodiscard]] bool test(uint32_t id) const {
        const std::size_t word = id >> 6;
        return word < words_.size() && ((words_[word] >> (id & 63)) & 1u) != 0;
    }
    /// The lowest id at or above `from` whose bit is set, or zero when there
    /// is none. Id zero is never a widget, so it is free to mean "done".
    [[nodiscard]] uint32_t nextFrom(uint32_t from) const {
        std::size_t word = from >> 6;
        if (word >= words_.size()) return 0;
        uint64_t bits = words_[word] & (~uint64_t{0} << (from & 63));
        while (bits == 0) {
            if (++word >= words_.size()) return 0;
            bits = words_[word];
        }
        return static_cast<uint32_t>((word << 6) |
                                     static_cast<unsigned>(std::countr_zero(bits)));
    }
    /// nextFrom, clearing the bit it hands back.
    uint32_t takeFrom(uint32_t from) {
        const uint32_t id = nextFrom(from);
        if (id != 0) reset(id);
        return id;
    }

private:
    std::vector<uint64_t> words_;
};

/// The settings windows: the game menu, the Interface, Video and Audio
/// options (where this client's own panels are too), the key bindings and the
/// chat settings. They stay where the interface puts them and are never
/// dragged - StartMoving leaves them be. A window of settings is opened,
/// changed and closed; one dragged half off the screen, or out of reach of a
/// headset's pointer, is a window that cannot be used.
inline bool isFixedSettingsWindow(std::string_view name) {
    static constexpr std::string_view kFixed[] = {
        "GameMenuFrame",   "InterfaceOptionsFrame", "VideoOptionsFrame",
        "AudioOptionsFrame", "KeyBindingFrame",     "ChatConfigFrame",
    };
    for (std::string_view fixed : kFixed) {
        if (name == fixed) return true;
    }
    return false;
}

struct Widget {
    uint32_t id = 0;
    WidgetKind kind = WidgetKind::Frame;
    uint32_t parent = 0;
    std::vector<uint32_t> children;
    std::string name;
    /// What CreateFrame was asked for - "Button", "StatusBar", "Texture".
    /// FrameXML branches on this constantly, and answering "Frame" for
    /// everything makes every one of those branches take the wrong side.
    std::string objectType = "Frame";
    uint32_t creationOrder = 0;

    std::vector<Anchor> anchors;
    /// DisableDrawLayer(layer): a bit per DrawLayer whose regions this frame
    /// does not draw (CSimpleFrame +500, 0x00490620); EnableDrawLayer clears
    /// it (0x00490600).
    uint8_t drawLayersOff = 0;
    bool highlightLayerOn = false;   ///< EnableDrawLayer("HIGHLIGHT")
    /// SetDontSavePosition (flag 0x80000 of +0xb4, 0x004a08c0).
    bool dontSavePosition = false;
    /// SetDepth (+0xc4) and IgnoreDepth (+0xcc): the frame's additive
    /// stereo depth, summed down through its parents (0x00491740).
    float depth = 0.0f;
    bool ignoreDepth = false;
    /// CreateTitleRegion / <TitleRegion> (+0xa8): the region a press inside
    /// of moves the frame (0x00495470), and on the region itself the mark
    /// that keeps it out of the drawing and out of GetRegions.
    uint32_t titleRegion = 0;
    bool isTitleRegion = false;
    /// SetIndentedWordWrap / indented="": every wrapped line after the first
    /// set in (font instance flag 0x20000, 0x0048e0e0/0x0048e600).
    bool indentedWordWrap = false;
    /// FontString:SetAlphaGradient(start, length) (0x0048d0f0): glyphs before
    /// `start` drawn whole, the next `length` fading out, the rest not drawn;
    /// start -1 for none.
    int alphaGradientStart = -1;
    int alphaGradientLength = 0;
    /// The image goes on past its edges (SetTexture's third argument, the XML's
    /// horizTile and vertTile).
    bool repeatAcross = false, repeatDown = false;
    /// SetHorizTile / SetVertTile / horizTile="" vertTile="" (texture +0x160
    /// flags 4 and 8, 0x0048cb60/0x0048cc30): the image repeats at its own size.
    bool horizTile = false;
    bool vertTile = false;
    float width = 0.0f;
    float height = 0.0f;
    bool shown = true;
    float alpha = 1.0f;
    /// What it is drawn with: its own times that of every frame it is in
    /// (+0xbc, +0xbd; 0x00491680). Of the draw order's last making.
    mutable float drawAlpha = 1.0f;
    /// Whether this frame takes the mouse. False by default, as in WoW, where a
    /// plain Frame is transparent to clicks until EnableMouse is called; Buttons
    /// switch it on for themselves.
    bool mouseEnabled = false;
    /// Whether the frame may be dragged around the screen, and which mouse
    /// buttons begin a drag on it. WoW keeps these separate: a bag window is
    /// movable and registers the left button for drag, while an item button
    /// registers for drag without being movable - dragging it picks the item up
    /// instead of moving the button.
    bool movable = false;
    /// Whether StartSizing will pick this frame up. A frame declares it in XML
    /// or is told by SetResizable; the chat window turns it off while docked.
    bool resizable = false;
    /// The bounds a resize is held inside, from SetMinResize/SetMaxResize.
    /// Zero means unbounded in that direction.
    float minResizeW = 0.0f;
    float minResizeH = 0.0f;
    float maxResizeW = 0.0f;
    float maxResizeH = 0.0f;
    /// Whether dragging is stopped at the screen edge. FrameXML declares it on
    /// 33 frames and addons set it on nearly every window they let the player
    /// move; without it a window dragged past the edge is gone for good, since
    /// the only way back is a drag on a title bar that is no longer reachable.
    bool clampedToScreen = false;
    // How far a clamped frame's left and lower edge may be past the screen's, and how
    // far its right and upper one have to stay clear of them (0x004893c0). Only read
    // when clampedToScreen is set.
    float clampInsetL = 0.0f, clampInsetR = 0.0f;
    float clampInsetT = 0.0f, clampInsetB = 0.0f;
    /// Whether clicking this frame brings it to the front of its strata. WoW
    /// calls it toplevel, and it is what stops one window staying buried under
    /// another once two overlap. FrameXML declares it on 102 frames.
    bool topLevel = false;
    /// Declared protected="true", itself or by a template (the client's
    /// region flag +0x60 0x10000, IsProtected's second answer). Insecure code
    /// may not move, size, show or hide such a frame in combat lockdown
    /// (0x00488540). The implicit kind - through its child frames and what is
    /// anchored to it - is WidgetTree::frameProtected's.
    bool protectedFrame = false;
    /// Whether the frame receives OnKeyDown and OnKeyUp, and whether it lets
    /// the key through afterwards. WoW consumes by default and passes on only
    /// when asked, which is why a dialog swallows the movement keys while it
    /// is up and nothing else does.
    bool keyboardEnabled = false;
    bool propagateKeys = false;
    /// The frame's own scale, and the product of it with every scale above it.
    ///
    /// A frame's width, height and anchor offsets are in its own units, and
    /// WoW multiplies them by the effective scale to place it. Addons lean on
    /// this to fit a panel where it would not otherwise go. When nothing sets a
    /// scale every effScale is 1 and the arithmetic in layoutWidget is a
    /// no-op, so a tree that never scales lays out exactly as it did before.
    /// How far in from each edge the frame actually answers the mouse.
    ///
    /// Positive shrinks, negative expands - WoW's sense. PaperDollFrame is the
    /// case that matters: it covers the whole character sheet and takes the
    /// mouse, and declares 30 off its right and 45 off its bottom so the
    /// transparent parts do not swallow clicks meant for what is behind them.
    float hitInsetLeft = 0.0f, hitInsetRight = 0.0f;
    float hitInsetTop = 0.0f, hitInsetBottom = 0.0f;

    /// Where a running Translation animation has moved the frame to, in
    /// interface units. Kept apart from the anchors so an animation that is
    /// stopped or interrupted leaves no trace in them - nudging the anchors
    /// instead would make every played animation permanent.
    float animOffsetX = 0.0f, animOffsetY = 0.0f;
    /// A Rotation animation's angle and the point it turns about (fractions
    /// of the region across and up, then an offset in its units): the
    /// region's art is drawn turned by it while the group plays.
    float animRadians = 0.0f;
    /// What the playing Scale animations size it by, and about where: a point
    /// of its rect and an offset. Drawn alone: its own scale and its anchors
    /// are as they were.
    float animScaleX = 1.0f, animScaleY = 1.0f;
    float animScaleFx = 0.5f, animScaleFy = 0.5f;
    float animScaleOx = 0.0f, animScaleOy = 0.0f;
    float animOriginFx = 0.5f, animOriginFy = 0.5f;
    float animOriginX = 0.0f, animOriginY = 0.0f;

    /// The rect this frame last reported through OnSizeChanged. Kept on the
    /// widget rather than in a map beside it: the pass runs every frame over
    /// every widget, and a hash lookup each was paying for a comparison that
    /// two floats here answer directly.
    float lastReportedW = 0.0f, lastReportedH = 0.0f;

    /// The layout generation this widget's rect was last resolved in. Zero
    /// means never, which is older than any generation.
    uint64_t resolvedGen = 0;
    /// WidgetTree::placedOnce's answer, and when it was given.
    uint64_t placedAt = 0;
    bool placedThen = false;

    /// How far a button's label shifts while the button is held. Declared as
    /// <PushedTextOffset> on 11 templates; it is the small movement that makes
    /// a button feel pressed rather than merely recoloured.
    float pushedTextOffsetX = 0.0f, pushedTextOffsetY = 0.0f;

    /// A button's label colour while the cursor is over it and while it is
    /// disabled, by its components (SetHighlightTextColor, SetDisabledTextColor:
    /// the interface before 3.0). Unset means draw it as its font says.
    bool  hasHighlightColor = false, hasDisabledColor = false;
    float highlightColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float disabledColor[4]  = {0.5f, 0.5f, 0.5f, 1.0f};

    /// A texture or a font string a script made, of no template: without a
    /// point of its own it is nowhere (0x00489230). One the XML declares, or a
    /// template, is given its points as it is loaded (0x004830e0, 0x004836d0),
    /// which the layout does for any other without them.
    bool needsPoint = false;
    bool isBarFill = false;   ///< a status bar's texture as an object: the bar draws it

    float scale = 1.0f;
    /// UIParent, the one of the XML and the one before it: the player's scale is its own.
    bool ofPlayersScale = false;
    float effScale = 1.0f;
    bool dragLeft = false;
    bool dragRight = false;
    /// Whether a drag put this frame where it is. The single anchor a move
    /// leaves behind has to give way the next time the interface positions the
    /// frame itself: a bag is re-anchored every time it opens, with a bare
    /// SetPoint and no ClearAllPoints, and a leftover anchor on a different
    /// point turns that into two constraints on one axis - which sizes the
    /// frame from them and opens a bag with no width.
    bool userMoved = false;
    /// The facing a model frame was told to show, in radians. FrameXML rotates
    /// a paperdoll by keeping its own running total and calling SetRotation
    /// with it, so this is absolute rather than a delta.
    float modelFacing = 0.0f;
    /// A label whose size came from measuring its own text, and the text that
    /// was measured. Without the second, a label sized once keeps that size
    /// forever - the character sheet's level line stayed the width of the
    /// placeholder its XML shipped with, long after it read something else.
    bool autoSized = false;
    /// A texture's width and height are its picture's, the one it has now
    /// (0x004817d0, 0x00481850): nothing was set.
    bool widthFromImage = false, heightFromImage = false;
    std::string measuredText;
    /// The size and face the rect above was measured with.
    ///
    /// Remembering only the text was not enough: the interface's own typeface
    /// is registered after the first frames have already been laid out, so a
    /// label measured before that kept a rect built from the fallback font and
    /// was never measured again, its text not having changed. Every one of them
    /// then drew glyphs wider than the box they were given.
    float measuredSize = 0.0f;
    std::string measuredFace;
    float measuredScale = 0.0f;   ///< and the frame's, where the text has pictures
    /// And what else its lines came of: another of any of it, and it is laid out anew, as
    /// each of the client's setters has it (+0x100 and +0x104 nothing again).
    struct TextLayout {
        float given = 0.0f, spacing = 0.0f;
        bool wordWrap = true, nonSpaceWrap = false, indented = false, heightGiven = false;
        friend bool operator==(const TextLayout&, const TextLayout&) = default;
    };
    TextLayout measuredLayout;
    /// A label that declared a width and left its height at zero: WoW's
    /// wrapping paragraph. The width is the box to wrap inside and the height
    /// is however many lines that takes - the opposite of autoSized, where the
    /// text decides the width and there is nothing to wrap to.
    ///
    /// `<AbsDimension x="285" y="0"/>` is the idiom, and it is what every
    /// block of prose in the interface is: quest descriptions and objectives,
    /// mail bodies, gossip greetings. Sizing those from their text instead put
    /// each on one line running far outside the frame that clips it, and left
    /// whatever anchored below sitting on top of the lines that should have
    /// pushed it down.
    bool wrapsToWidth = false;
    /// A label held by its left and right, without a width of its own: it is as tall
    /// as its text's own lines (0x00483fa0), and what of it does not fit between its
    /// sides is cut (0x00483a40).
    bool wrapsBetweenAnchors = false;
    /// A height was set (+0x58): its text does not change it.
    bool heightGiven = false;

    FrameStrata strata = FrameStrata::Medium;
    bool strataExplicit = false;
    int level = 0;
    bool levelExplicit = false;
    DrawLayer layer = DrawLayer::Artwork;

    // Texture regions.
    std::string texturePath;
    float texCoord[4] = {0.0f, 1.0f, 0.0f, 1.0f};   ///< left, right, top, bottom

    /// SetTexCoord's other form: a UV per corner, which is how the interface
    /// rotates a texture. Eight numbers in WoW's order - upper-left,
    /// lower-left, upper-right, lower-right - and only meaningful while
    /// texCoordRotated is set.
    ///
    /// The paperdoll's flyout arrow is the case that matters: the same art
    /// serves the left-hand slots pointing down and the right-hand slots
    /// pointing sideways, and the sideways one is the rotated form. Reading
    /// only the first four numbers of it mapped the art into a 16x38 frame at
    /// the wrong angle, which drew as a pale vertical bar beside the slot.
    bool  texCoordRotated = false;
    float texCoordQuad[8] = {0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f};
    /// A texture's per-corner colours from SetGradient / SetGradientAlpha
    /// (0x00487b00), in its vertex order: upper-left, lower-left, upper-right,
    /// lower-right. SetVertexColor puts the four back to one.
    bool gradient = false;
    float gradientColor[4][4] = {};
    float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    bool solidColor = false;    ///< SetTexture(r,g,b[,a]) rather than a file.
    float solid[4] = {1.0f, 1.0f, 1.0f, 1.0f};  ///< the image of one, which the colour tints
    /// A unit's face, claimed by SetPortraitTexture (ui/portrait_claims.hpp).
    ///
    /// The interface's own portraits are circular images with transparent
    /// corners, and the art around them is drawn to cover a circle. A live
    /// render is a square with a corner in each of those places, so the
    /// renderer draws one as a disc - see the live-texture branch.
    bool isUnitPortrait = false;
    /// SetPortraitToTexture's image (0x00516970 -> 0x00619330): the file made
    /// into a round portrait texture, its corners clear. Any SetTexture after
    /// it is an ordinary texture again.
    bool portraitDisc = false;

    // Backdrop, the bordered panel look most of the original interface is
    // built from. The edge file is a strip of eight square tiles - verified
    // against the art: UI-Tooltip-Border is 128x16 and UI-DialogBox-Border
    // 256x32, both exactly eight tiles wide.
    bool hasBackdrop = false;
    std::string bgFile;
    std::string edgeFile;
    bool  tileBackground = false;
    float edgeSize = 16.0f;
    /// The background's repeat as the backdrop table gave it, which only
    /// GetBackdrop hands back; the draw tiles at the edge size.
    float backdropTileSize = 0.0f;
    float insetLeft = 0.0f, insetRight = 0.0f, insetTop = 0.0f, insetBottom = 0.0f;
    float backdropColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float borderColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};

    // StatusBar. Health, mana, cast bars and experience are all this one type.
    bool  isStatusBar = false;
    /// A slider shares the bar's range and value but is dragged rather than
    /// filled, and draws a thumb at the value instead of a fill to it.
    bool  isSlider = false;
    /// A cooldown darkens what it covers and wipes clear as the time runs out.
    /// Start is on the same clock GetTime answers with; zero duration means
    /// nothing is running.
    /// An edit box holds its own text and a cursor into it, rather than the
    /// font string a label uses: what is typed has to survive between frames
    /// and the caret has to know where it sits.
    /// A scroll frame shows a window onto a taller child. The child is laid
    /// out at its full size and moved by the scroll offset; what falls outside
    /// the frame is clipped rather than drawn.
    /// Whether the frame asked for the wheel. False by default, as in WoW,
    /// where a frame ignores it until EnableMouseWheel is called - which is
    /// what keeps the wheel zooming the camera everywhere else.
    bool  wheelEnabled = false;
    /// A disabled button is greyed and takes no clicks. True by default, as a
    /// button is until something disables it.
    bool  enabled = true;
    /// Whether OnEnter and OnLeave still run once this is disabled. WoW does
    /// not fire them on a disabled button unless the XML asks, which is how a
    /// greyed control explains *why* it is greyed: five templates here declare
    /// it, MainMenuBarMicroButton and LootRollButtonTemplate among them.
    bool  motionScriptsWhileDisabled = false;
    /// Whether this region is one of its owner's state textures, and which.
    ButtonArt buttonArt = ButtonArt::None;
    /// A button's, kept as its state changes.
    ButtonArtShown artShown;
    /// Whether a check button is checked, which decides between its checked
    /// art and none.
    bool  checked = false;
    /// A button's state (+0x2a8): disabled, normal or pushed - by the mouse
    /// or by SetButtonState, whose lock keeps it as it is whatever the mouse
    /// does -, and whether a click of it is under way, which does not nest.
    enum class ButtonState : uint8_t { Disabled, Normal, Pushed };
    bool pushed = false;
    bool stateLocked = false;
    /// AllowAttributeChanges (+0xb4 0x8000).
    bool attributesAllowed = false;
    bool inClick = false;
    /// When it was last clicked, for a double click; 0 after one.
    double lastClickAt = 0.0;
    [[nodiscard]] ButtonState buttonState() const {
        return !enabled ? ButtonState::Disabled : pushed ? ButtonState::Pushed : ButtonState::Normal;
    }
    /// 0x0096fe30, the state given and the lock with it.
    void setButtonState(ButtonState state, bool lock) {
        stateLocked = lock;
        enabled = state != ButtonState::Disabled;
        pushed = state == ButtonState::Pushed;
        artShown.note(static_cast<ButtonArtShown::Art>(state));
    }
    /// The mouse down on it (0x0096fa80), and up, dragging or the button
    /// hidden (0x0096fb60, 0x0096f440, 0x0096f410).
    void mouseButtonState(bool down) {
        if (!enabled || stateLocked) return;
        pushed = down;
        artShown.note(static_cast<ButtonArtShown::Art>(buttonState()));
    }
    /// 0x00970440: whether that is a change, for OnEnable or OnDisable.
    bool setEnabled(bool on) {
        if (on == enabled) return false;
        setButtonState(on ? ButtonState::Normal : ButtonState::Disabled, false);
        return true;
    }
    /// Whether a click begins (0x0096fd70): not of a button that is disabled,
    /// nor within a click of it. inClick goes as it ends.
    bool beginClick() {
        if (!enabled || inClick) return false;
        inClick = true;
        return true;
    }
    /// A release on it at `now`, which clicks it: whether that is a double
    /// click instead (0x0096fb60) - with a handler for one, within 300 ms of
    /// the click before it.
    bool releaseIsDouble(bool handlesDouble, double now, double limit = 0.3) {
        if (handlesDouble && lastClickAt > 0.0 && now - lastClickAt <= limit) {
            lastClickAt = 0.0;
            return true;
        }
        lastClickAt = now;
        return false;
    }
    /// Highlight held on regardless of the cursor, which is how a selected tab
    /// stays lit once it has been clicked.
    bool  highlightLocked = false;

    bool  isScrollFrame = false;
    uint32_t scrollChild = 0;
    float scrollX = 0.0f, scrollY = 0.0f;
    /// The range last reported to the interface. A scroll bar sizes and
    /// enables itself from OnScrollRangeChanged, so the change has to be
    /// noticed and announced rather than merely being true.
    /// The scroll range as last worked out (0x0096b4c0: +0x2a8, +0x2a4), which
    /// is also what the getters answer.
    float reportedRangeX = -1.0f, reportedRangeY = -1.0f;

    bool  isEditBox = false;
    /// Whether this box takes the keyboard, where none has it, as it is shown
    /// and as a key is pressed. On unless it is told otherwise (+0x2a0 bit 0,
    /// 0x00966b70): FrameXML tells nearly every box otherwise that is not the
    /// one thing to type in.
    bool  editAutoFocus = true;
    /// Where an edit box's text starts inside its own frame: at its edge
    /// without <TextInsets> (0x00966b70).
    float textInsetLeft = 0.0f, textInsetRight = 0.0f;
    float textInsetTop = 0.0f, textInsetBottom = 0.0f;
    std::string editText;
    size_t cursorPos = 0;
    /// The selected run, as byte offsets into editText, when there is one.
    ///
    /// HighlightText(start, stop) sets it and the interface uses it for one
    /// thing above all: autocomplete writes the completed name and highlights
    /// the part it added, so the next character typed replaces the completion
    /// rather than being appended to it. Without a selection, typing "Thr"
    /// into a whisper gave "Thrall" and the next keystroke made "Thralla".
    bool   hasSelection = false;
    size_t selStart = 0;
    size_t selEnd = 0;
    /// The lines sent from it, which FrameXML hands to AddHistoryLine and the
    /// arrows walk. How many are kept is historyLines': several boxes ask for
    /// none.
    EditHistory editHistory;
    /// Declared with ignoreArrows: left and right do not move the cursor, so
    /// they reach the game instead and a player can turn while typing.
    bool editIgnoreArrows = false;
    bool  editFocused = false;
    bool  editNumeric = false;
    bool  editMultiLine = false;
    /// Where its lines start in its text (edit_lines.hpp), and what that was
    /// worked out from.
    mutable std::vector<size_t> editStarts{0};
    mutable std::string editStartsText, editStartsFace;
    mutable float editStartsWidth = -1.0f, editStartsSize = -1.0f;
    /// Of a box of one line, where what it shows of it ends and the caret it
    /// was worked out for (editShown).
    mutable size_t editShownEnd = 0, editStartsCaret = static_cast<size_t>(-1);
    int   editMaxLetters = 0;   ///< Zero is no limit, which is WoW's default.
    /// SetMaxBytes / <FontString bytes="">: the most bytes the text may hold,
    /// kept as the client keeps it (+0x2c4) - one under the number given,
    /// the terminator's byte - and -1 for no limit (0x009764e0). Separate from
    /// the letter limit: a box can have both and both hold (0x00965960).
    int   editMaxBytes = -1;
    /// Whether the markup that draws nothing counts against that limit. WoW's
    /// default is no, and four boxes in the interface ask for yes - the macro
    /// editor among them, where the escapes are the point.
    bool  countInvisibleLetters = false;
    /// SetPassword / password="true" (CSimpleEditBox flag 8): the text drawn
    /// as one '*' a byte, and copying it puts nothing on the clipboard.
    bool  editPassword = false;
    /// SetBlinkSpeed / blinkSpeed="": the caret shows and hides once every
    /// this many seconds, 0.5 from the constructor (0x00966b70); 0 never
    /// blinks.
    float editBlinkSpeed = 0.5f;
    /// The caret's own blink (0x00967670): focused time gathered since it last
    /// turned (+0x2fc), whether it is showing, and where it stood, since a
    /// caret that moves starts its count again shown (0x00964a90).
    mutable float editCaretClock = 0.0f;
    mutable bool  editCaretShown = true;
    mutable size_t editCaretAt = 0;

    /// Whether a label too long for its box breaks onto another line. On, as
    /// WoW has it - a FontString given a width wraps inside it, and nothing
    /// here did, so every one of them drew a single line straight out of its
    /// own frame.
    bool  wordWrap = true;
    /// Break inside a word when a single word is wider than the box. Thirty-six
    /// labels ask for it, all of them prose in a narrow column.
    bool  nonSpaceWrap = false;
    /// Lines the last wrap produced, so the height a wrapped label reports
    /// matches what is drawn. FrameXML sizes panels from GetStringHeight.
    ///
    /// Mutable because it is a record of what the renderer did, not part of
    /// what the frame is - the draw pass holds every widget const and this is
    /// the one thing it learns.
    mutable int wrappedLines = 1;

    bool  isCooldown = false;
    /// A MovieFrame: draws its movie (WidgetRenderer::drawMovie).
    bool  isMovieFrame = false;
    bool  isQuestAreas = false;   ///< a QuestPOIFrame: the quests' areas are drawn in it
    bool  isMinimap = false;      ///< a Minimap frame: the map is drawn at its strata and level (T603)
    /// Its time and its star's (ui/cooldown_sweep.hpp).
    cooldown_sweep::State cooldown;
    /// The shade grows instead of shrinking. An ability's cooldown shrinks as
    /// it becomes usable again; an aura's timer on a unit frame grows as the
    /// aura runs out, and the target frame and the totem bar both ask for
    /// that.
    bool  cooldownReverse = false;
    /// A bright line along the sweeping edge, which the target frame and the
    /// rune bar ask for.
    bool  cooldownDrawEdge = false;
    float sliderStep = 0.0f;
    std::string thumbTexture;
    /// The slider's grip, as a region rather than a file. A <ThumbTexture>
    /// declares a size and no anchors at all, because in WoW the slider is what
    /// puts it where the value says - so the layout moves it along the track
    /// (the same thing already done for the colour picker's thumbs). Left at 0
    /// for a slider that never declared one.
    uint32_t thumbRegion = 0;
    float barMin = 0.0f, barMax = 1.0f, barValue = 0.0f;
    /// The bar's flags (+0x29c in the client, 2 and 4): a range has been set,
    /// and a value has. SetValue does nothing until the first, and a new range
    /// or step re-applies the value only once the second holds (0x00961800,
    /// 0x00961890, 0x0096c090).
    bool  barRangeSet = false;
    bool  barValueSet = false;
    std::string barTexture;
    float barColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    /// Which layer the bar's fill draws in. In the real client the fill is a
    /// region like any other and <StatusBar drawLayer="..."> is its layer;
    /// here it is drawn by the bar itself, so the bar carries the layer and
    /// sorts by it. ARTWORK is WoW's default for a bar that does not say.
    DrawLayer barLayer = DrawLayer::Artwork;
    bool  barVertical = false;
    /// SetRotatesTexture / rotatesTexture="true" (0x00961d70): the art is
    /// turned a quarter, its top running down the bar's left.
    bool  barRotatesTexture = false;

    /// Fraction filled, clamped. A zero or inverted range reads as empty rather
    /// than dividing by nothing.
    float barFraction() const {
        const float span = barMax - barMin;
        if (span <= 0.0f) return 0.0f;
        const float f = (barValue - barMin) / span;
        return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
    }

    /// A SimpleHTML holds one block of text on the frame itself, the way an
    /// edit box and a message frame do - the interface calls SetText on the
    /// frame rather than on a font string inside it. ItemTextFrame's page is
    /// one, which is why a letter opened to a blank page: the words were set
    /// and stored, and nothing drew text for anything but a FontString.
    ///
    /// Text that opens with <HTML> is read as a document - paragraphs,
    /// headings, breaks and pictures, see simple_html.hpp - and anything else
    /// is drawn as it stands, which is what most letters and books are.
    bool  isSimpleHtml = false;
    /// SetHyperlinkFormat / hyperlinkFormat="..." (0x0096c770): how an <A>
    /// is written, href then text.
    std::string htmlLinkFormat = kDefaultHyperlinkFormat;
    /// The fonts of its headings (+0x2d0 + 4 * element): font strings that are nowhere, made as
    /// one is set. One without a face is as its paragraphs (0x0096cc90).
    uint32_t htmlHeadingFont[3] = {0, 0, 0};
    /// How far down from its top its text reaches, in interface units, as the
    /// sizing pass laid it out. The client's paragraphs are font strings in it,
    /// each anchored under the last and as wide as the page (0x0096cc90), and
    /// a scroll frame's range is the union of its child's rect with what is in
    /// it (0x0096b4c0 -> 0x004913c0): a page taller than the frame scrolls,
    /// while the frame's own rect stays as its XML declares.
    float htmlTextHeight = 0.0f;
    /// A scrolling message frame keeps its own lines rather than a single
    /// string: chat is a list that grows at one end and falls off the other,
    /// and the frame draws as many as fit from the bottom up.
    bool  isMessageFrame = false;
    /// A line, and the three values the chat history hangs off it.
    ///
    /// FrameXML passes them to AddMessage and reads them back with
    /// GetMessageInfo when it moves a conversation into its own window - so
    /// they have to survive the round trip or the copy has nothing to copy.
    /// accessId groups the lines of one conversation; extra is the token that
    /// says which kind of chat it was.
    ///
    /// extra has to come back the same type it went in. The interface hands it
    /// straight to a table lookup, and for chat lines it is a number - handed
    /// back as text it keys nothing, which reads as "this line has no kind"
    /// rather than as a mistake.
    struct Message {
        std::string text;
        float color[4];
        /// The alpha the line holds until its fade starts: a plain message
        /// frame's AddMessage takes one at argument 6 (0x00960420); the fade
        /// then writes its own over it (0x00968a60), not a product with it.
        float holdAlpha = 1.0f;
        float age = 0.0f;
        /// The display lines it wraps to, as the last draw measured it, and
        /// at what width; arrived while the frame was scrolled back, so the
        /// view is to move back by its lines once they are known.
        mutable int rows = 1;
        mutable float rowsWidth = -1.0f;
        mutable bool scrollCredit = false;
        double lineId = 0.0;
        double accessId = 0.0;
        bool hasExtra = false;
        bool extraIsNumber = false;
        double extraNumber = 0.0;
        std::string extra;
    };
    std::deque<Message> messages;
    /// How long a message stays before it fades out, in seconds, and how long
    /// the fade itself takes: ten and three from both message frames'
    /// constructors (0x0096a2f0, CSimpleMessageFrame's), for a frame that
    /// declares neither. A display time of 0 fades at once; both 0 and the
    /// line never goes (0x00968a60).
    float messageDuration = 10.0f;
    float messageFadeDuration = 3.0f;
    /// Whether a new message goes above the ones already there. UIErrorsFrame
    /// asks for insertMode="TOP"; a chat frame does not.
    bool  messagesInsertTop = false;
    /// SetFading / fade="": whether lines fade at all once their time is up -
    /// on from the constructor (0x0096a2f0).
    bool  messageFading = true;
    /// GetCurrentLine: the slot of the newest line in the client's ring of
    /// maxLines (+0x2c4), -1 with none.
    int   messageRingLine = -1;
    /// Extra space between message lines, which SetPadding sets. WoW's default
    /// is none; the 15% used here is the leading a line already carries.
    float messagePadding = 0.0f;
    size_t maxMessages = 128;
    /// A ScrollingMessageFrame's before anything is said of it (0x00812720).
    static constexpr size_t kNewMessageLines = 8;
    /// Every display line the history holds, as the last draw measured them.
    mutable int messageLinesTotal = 0;
    /// How far back through the history the frame has been scrolled, in lines.
    mutable int messageScroll = 0;
    /// How many messages the last draw fitted on screen, which is the page
    /// PageUp and PageDown turn and GetNumLinesDisplayed answers.
    mutable int messagesDisplayed = 0;

    /// A tooltip holds lines the same way, but draws them from the top and
    /// sizes itself to fit them - which is the part a chat frame does not do,
    /// because a tooltip has no size of its own until it has something to say.
    bool  isTooltip = false;
    /// The anchor type SetOwner or SetAnchorType left, numbered as the client
    /// stores it (0x0061d650); 9 is ANCHOR_NONE.
    int   tooltipAnchorType = 9;
    /// The offsets SetOwner or SetAnchorType gave, which ANCHOR_CURSOR_RIGHT
    /// adds to the cursor each frame (0x0061b2e0).
    float tooltipAnchorX = 0.0f, tooltipAnchorY = 0.0f;
    /// Seconds left of a FadeOut, 0 for none (0x0061d940: two, the last one
    /// fading).
    float tooltipFadeLeft = 0.0f;
    /// The frame this tooltip was last given by SetOwner. A tooltip is hidden
    /// when its owner stops being visible - see hideOrphanedTooltips.
    uint32_t tooltipOwnerId = 0;
    /// Whose tooltip this is, as the unit token SetUnit was given.
    ///
    /// GameTooltip:IsUnit(token) is the one question asked of it, and
    /// gametooltip.xml asks it inside OnTooltipSetUnit to decide whether to
    /// colour the name by reaction. Kept as the token rather than a guid
    /// because this layer knows nothing about guids; the binding resolves both
    /// sides when it compares, so a tooltip set for "target" answers yes to
    /// "mouseover" when they are the same unit.
    std::string tooltipUnit;
    struct TooltipLine {
        std::string left, right;
        float lc[4]; float rc[4];
        /// Whether this line breaks to fit rather than making the whole
        /// tooltip as wide as itself. FrameXML asks for it on every line of
        /// prose - an item's flavour text, a spell's description, a newbie
        /// tip - and the flag was read off the call and dropped, so one long
        /// sentence stretched the tooltip across the screen.
        bool wrap = false;
        /// A picture in front of the line, as tall as the line and tinted -
        /// the threat status icon a unit's tooltip ends with (0x00621070 ->
        /// 0x0061c8b0 with a colour). Empty for none.
        std::string icon;
        uint32_t iconWidget = 0;   ///< the tooltip's own texture that shows it
        /// Lines the wrap produced, filled by the sizing pass so the draw and
        /// the height agree on how tall this line is.
        mutable int lines = 1;
        /// Whether each side's font string (<name>TextLeft<n>, TextRight<n>)
        /// is shown, once something other than AddLine has decided it - a
        /// Show or Hide on it, or a write to it, which carries its state
        /// over. -1 is AddLine's own rule: shown where the side has text
        /// (0x0061fec0). A hidden side keeps its row and draws nothing.
        int8_t leftShown = -1, rightShown = -1;
        /// Where it is broken, 0 for not at all, and its font's height - of
        /// the sizing pass (tooltip_layout.hpp).
        float wrapAt = 0.0f;
        float size = 0.0f;
        [[nodiscard]] bool leftVisible() const {
            return leftShown < 0 ? !left.empty() : leftShown != 0;
        }
        [[nodiscard]] bool rightVisible() const {
            return rightShown < 0 ? !right.empty() : rightShown != 0;
        }
    };
    std::vector<TooltipLine> tooltipLines;
    /// What the item an item tooltip is filled with has beside its template - its enchants and
    /// what it rolled -, for the builder to put in where they belong (0x006277f0).
    struct TooltipRoll {
        enum Part : uint8_t { Title = 1, Enchants = 2, Stats = 4, All = 7 };
        uint32_t itemId = 0;
        uint32_t permanentEnchant = 0, temporaryEnchant = 0;
        /// What is left of the temporary enchant, in ms; 0 for none told.
        uint32_t temporaryEnchantMs = 0;
        int32_t randomPropertyId = 0;
        uint32_t suffixFactor = 0;
        uint8_t put = 0;   ///< the Parts that are in
    };
    std::optional<TooltipRoll> tooltipRoll;
    /// Whether the item builder put in a line that counts down - a lock, a duration, a
    /// temporary enchant's time or a cooldown (0x006277f0's answer, which SetBagItem and
    /// SetInventoryItem hand on). Cleared with the lines.
    bool tooltipTimedLine = false;
    /// Stand-ins for GameTooltipTextLeft1..N, created on demand by whatever
    /// asks to be anchored to one. FrameXML positions things against a
    /// tooltip's individual lines - SetTooltipMoney hangs the coin frame off
    /// TextLeft<NumLines()> - and the lines here are strings in the vector
    /// above rather than regions with a rect, so those names resolved to
    /// nothing and the anchor silently fell back to the tooltip itself. Index
    /// i holds the region standing in for line i + 1; the sizing pass gives
    /// each one the box its line occupies.
    std::vector<uint32_t> tooltipLineAnchors;
    /// GameTooltipTextRight1..N the same way, index i for line i + 1. Both
    /// are the line font strings mirrorTooltipLines writes the lines into
    /// (ui/tooltip_line_strings.hpp).
    std::vector<uint32_t> tooltipRightStrings;
    /// On a font string standing for a tooltip line: that tooltip, the line
    /// (from 0) and the side. The tooltip draws the line itself, so a font
    /// string with an owner is not drawn on its own; a write to it is carried
    /// into the line (tooltipLineStringChanged). 0 for any other font string.
    uint32_t tooltipLineOwner = 0;
    uint32_t tooltipLineIndex = 0;
    bool tooltipLineRight = false;
    /// A floor on the width the sizing pass may settle on, from
    /// SetMinimumWidth. FrameXML uses it to keep a money frame from being
    /// clipped by a tooltip narrower than the coins it is about to draw:
    /// SetTooltipMoney measures the money frame, asks the tooltip whether it is
    /// already that wide, and widens it if not.
    float tooltipMinWidth = 0.0f;
    /// SetMinimumWidth's force flag, what GetMinimumWidth answers second.
    bool tooltipMinWidthForced = false;
    /// GameTooltip:SetPadding's one value (0x0061d150).
    float tooltipPadding = 0.0f;
    /// The width the sizing pass wrapped this tooltip's lines at, in interface
    /// units, and the width the draw must wrap them at too.
    ///
    /// The two used to arrive at it separately: the sizing pass counted rows
    /// by wrapping at a width it computed, and the draw wrapped at whatever
    /// the anchor solve had made the frame. They agreed by coincidence. When
    /// they did not, the text wrapped to more rows than `lines` recorded and
    /// every block after the first was drawn on top of the one before it -
    /// the micro button's tooltip put its framerate over its latency.
    float tooltipWrapWidth = 0.0f;

    // FontString regions.
    std::string text;
    float fontHeight = 12.0f;
    /// Items a model frame has been asked to try on, as ItemDisplayInfo id
    /// and inventory type. The dressing room's contents belong to the frame
    /// rather than to the application: a second one would have its own, and
    /// closing this one is what empties it.
    struct TryOnItem {
        uint32_t displayInfoId;
        uint8_t inventoryType;
        uint32_t itemId = 0;
        uint32_t visual = 0;   ///< the ItemVisuals row of the link's enchants (0x00597fc0)
    };
    std::vector<TryOnItem> tryOnItems;
    /// Items asked for and not known yet: tried on as the server answers
    /// (0x005980b0).
    std::vector<uint32_t> tryOnAsked;
    /// Undress was asked (0x00597ba0): the frame's own figure has every item
    /// slot and both hands emptied, under whatever is tried on after. Dress,
    /// RefreshUnit and SetUnit build the figure from the unit again
    /// (0x005977e0), which puts it all back.
    bool undressed = false;

    /// What a model frame shows: whichever it was told last. A PlayerModel
    /// keeps the unit or the creature through its hiding (+0x368, +0x378).
    enum class ModelSource : uint8_t { None, File, Unit, Creature };
    ModelSource modelSource = ModelSource::None;
    /// The unit a PlayerModel shows a copy of (+0x368), by guid.
    uint64_t modelUnit = 0;
    /// The file of the model a unit or a creature is shown by.
    std::string modelShown;
    /// SetPosition and SetModelScale as the model came, where its camera stays
    /// (rendering/figure_camera.hpp).
    float modelCameAt[3] = {0.0f, 0.0f, 0.0f};
    float modelCameScale = 1.0f;
    /// The way SetRotation last turned it (0x005970f0), counted.
    int modelTurn = 0;
    uint32_t modelTurnSerial = 0;
    /// A PlayerModel or one made from it.
    [[nodiscard]] bool isPlayerModel() const {
        return objectType == "PlayerModel" || objectType == "DressUpModel" || objectType == "TabardModel";
    }
    /// SetRotation: an absolute facing, and the way there.
    void turnModelTo(float facing) {
        modelTurn = facing > modelFacing ? 1 : facing < modelFacing ? -1 : 0;
        ++modelTurnSerial;
        modelFacing = facing;
    }

    /// A creature this model frame has been told to show, by display id. Set
    /// by whichever binding decides - the stable's paperdoll is told a slot
    /// and resolves it - and read by the render loop, which is where the
    /// model is actually built. Zero is "nothing chosen".
    uint32_t modelDisplayId = 0;
    /// The creature a model frame was told to show (0x00597960), by its entry:
    /// what it looks like is known once the creature is.
    uint32_t modelCreature = 0;
    void setModelCreature(uint32_t entry) {
        modelCreature = entry;
        modelDisplayId = 0;
    }
    /// The display shown, asked for of `displayOf(entry)` until it is known.
    template <typename DisplayOf>
    uint32_t shownDisplay(DisplayOf&& displayOf) {
        if (modelDisplayId == 0 && modelCreature != 0) modelDisplayId = displayOf(modelCreature);
        return modelDisplayId;
    }

    /// A model frame's model file (Model:SetModel, <Model file="">,
    /// 0x0095f990) and the client's pose for it (0x0095fba0): SetPosition
    /// (+0x31c), SetModelScale (+0x32c), SetCamera (+0x2a8, -1 none) and
    /// SetSequence. Drawn by the frame loop through a ModelFrameView.
    std::string modelFile;
    float modelPosition[3] = {0.0f, 0.0f, 0.0f};
    float modelScale = 1.0f;
    int modelCamera = -1;
    int modelSequence = -1;
    int modelSequenceTime = 0;          ///< SetSequenceTime's time, ms
    uint32_t modelSequenceSerial = 0;   ///< bumped by each SetSequence/SetSequenceTime
    std::string modelIconTexture;       ///< ReplaceIconTexture (0x00960320)
    /// Held at the middle of its frame (0x005446f0, 0x00545ff0): the world
    /// map's arrows and its ping. The frame loop sets the position.
    bool modelCentered = false;
    /// How far about a model frame without a size its model is drawn: the client
    /// draws a model wherever it is, its frame's rect does not cut it (0x005448a0's
    /// arrows are in frames of 0 by 0).
    float modelPad = 0.0f;
    /// Model:SetLight (0x00960d20 -> 0x00960a10, the M2Light at +0x2b0):
    /// enabled, omni (a point at lightVec, else a direction along it), and
    /// the ambient and diffuse colours already times their intensities.
    bool modelLightEnabled = false;
    bool modelLightOmni = true;
    float modelLightVec[3] = {0.0f, 0.0f, 0.0f};
    float modelLightAmbient[3] = {1.0f, 1.0f, 1.0f};
    float modelLightDiffuse[3] = {1.0f, 1.0f, 1.0f};
    /// A plain Model starts without one, its colours white (0x0095f680); a PlayerModel has
    /// its own on (0x00597370).
    void takePlayerModelLight() {
        if (!isPlayerModel()) return;
        modelLightEnabled = true;
        modelLightOmni = false;
        modelLightVec[1] = 1.0f;
        for (float& v : modelLightAmbient) v = 0.7f;
        modelLightDiffuse[0] = modelLightDiffuse[1] = 0.8f;
        modelLightDiffuse[2] = 0.64f;
    }
    /// The frame's fog (+0x330 bit 0, colour +0x334, near +0x338, far +0x33c):
    /// SetFogColor turns it on, ClearFog off; near starts at 0, far at 1.
    bool modelFogEnabled = false;
    float modelFogColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float modelFogNear = 0.0f;
    float modelFogFar = 1.0f;

    /// A TabardModel's design (+0x380..+0x390): emblem style and colour,
    /// border style and colour, background colour - game/tabard_design.hpp.
    std::array<int32_t, 5> tabardDesign{};

    /// The colour a ColorSelect frame is showing, as r, g, b. Its own state
    /// rather than the frame's tint: a colour picker draws its wheel in every
    /// colour and this is only the one being chosen.
    float pickerColor[3] = {1.0f, 1.0f, 1.0f};
    /// The same colour as hue, saturation and value, which is what the wheel
    /// and the bar actually move. Kept beside the RGB rather than derived from
    /// it because the conversion is lossy in exactly the places a picker sits:
    /// black has no hue and grey has no saturation, so dragging the value bar
    /// down to zero and back would lose the colour that was being chosen.
    float pickerHSV[3] = {0.0f, 0.0f, 1.0f};

    /// Which part of a colour picker this region is, if any. The four are
    /// declared in XML as their own elements rather than inside a Layer -
    /// <ColorWheelTexture> and friends - and each is placed and drawn from the
    /// colour its ColorSelect parent holds.
    enum class ColorRole : uint8_t { None, Wheel, WheelThumb, Value, ValueThumb };
    ColorRole colorRole = ColorRole::None;
    /// On the ColorSelect: the region set for each of the four roles (+0x2a0
    /// ..), which GetColorWheelTexture and the rest hand back (0x00970830..).
    uint32_t pickerRegion[5] = {0, 0, 0, 0, 0};

    /// Which named font object this region's type settings came from, so
    /// GetFontObject can hand it back. The fields copied out of one do not add
    /// up to the object itself, and FrameXML passes the object around - the
    /// options panels read a control's font object to get the colour to put a
    /// label back to when the control is re-enabled.
    std::string fontObjectName;
    /// What of a font object's it has set itself and takes from none any more
    /// (font_follow.hpp).
    uint8_t fontOwn = 0;
    /// SetNonBlocking (texture flag 1, 0x0048caa0) and EnableJoystick (frame
    /// flag 0x10 of +0xd8, 0x004a11d0).
    bool nonBlocking = false;
    bool joystickEnabled = false;
    /// SetBlendMode (0x0048c040), alphaMode.
    TextureBlend blend = TextureBlend::Blend;
    /// Texture:SetDesaturated - drawn as its luminance, untinted
    /// (Desaturate.bls, CSimpleTop's 0x00483060).
    bool desaturated = false;
    /// Drawn white by its alpha alone: the emblem a TabardModel put on it
    /// (GetUpperEmblemTexture, 0x00599890), until another texture is set.
    bool emblemMask = false;

    /// A texture the client renders rather than one read from a file - a unit
    /// portrait is a live view of the character, not an image on disk. Zero
    /// means the path above is used instead.
    uint64_t externalTexture = 0;
    bool externalPremultiplied = false;   ///< its colours have their alpha in them

    /// The typeface a font object named, as it wrote it. Empty means
    /// whatever the renderer is already using.
    std::string fontFace;
    /// A dark copy of the text, offset. Distinct from the outline, which
    /// surrounds the glyphs on all sides; a shadow falls on one.
    bool  hasShadow = false;
    float shadowX = 1.0f, shadowY = -1.0f;
    float shadowColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    /// Its font's flags by their names (font_flags.hpp).
    std::string fontOutline;
    /// Extra space between wrapped lines, which FrameXML reads back.
    float lineSpacing = 0.0f;
    /// What of the text its box shows (text_wrap.hpp fitText), and what that
    /// was worked out from.
    mutable std::string fittedText, fittedFrom, fittedFace;
    mutable float fittedWidth = -1.0f, fittedSize = -1.0f;
    mutable int fittedLines = -1;
    mutable bool fittedNonSpace = false;
    std::string justifyH = "CENTER";
    /// TOP, MIDDLE or BOTTOM. FrameXML declares it on 93 font strings - a
    /// multi-line label in a fixed box sits differently for each.
    std::string justifyV = "MIDDLE";

    /// Minimap zoom step, 0 to 5, starting where the client's minimapZoom
    /// does (3). Kept here rather than in Lua because the interface sets it
    /// through one button and reads it back through another.
    int zoomLevel = rendering::minimap_zoom::kDefaultLevel;
    /// Whether that step is the inside one: the client keeps minimapZoom and
    /// minimapInsideZoom apart, and the frame loop says which the map is on.
    bool zoomIndoors = false;

    /// Whether a link drawn in this frame answers a click. FCF_SetUninteractable
    /// turns it off for a chat window the player has made click-through, and the
    /// GM chat addon turns it off while a ticket is being written. Enabled is
    /// the default because every frame that draws links wants them live.
    bool hyperlinksEnabled = true;

    /// A Minimap:PingLocation the interface asked for, in minimap-local
    /// interface units from its centre with +y up. Parked here for the same
    /// reason the zoom is: turning it into a world position needs the map's
    /// view radius and the camera bearing, and Lua can reach neither. The
    /// frame loop picks it up and clears the flag.
    bool pingRequested = false;
    float pingX = 0.0f, pingY = 0.0f;

    // Filled in by layout(). Screen rect in WoW coordinates: origin bottom-left.
    float left = 0.0f, bottom = 0.0f, rectW = 0.0f, rectH = 0.0f;
    /// Shown, with every ancestor shown. This is what WoW's IsVisible answers
    /// and what decides whether an OnUpdate runs.
    ///
    /// Distinct from `visible` below, which is this AND has somewhere to be
    /// drawn. A frame with no anchors is not drawn - that is WoW's rule and
    /// the reason a stray unanchored panel does not land in the middle of the
    /// screen - but it is still running. Eight of FrameXML's driver frames are
    /// exactly that: created by CreateFrame, never positioned, existing only
    /// to carry an OnUpdate. frameFadeManager drives every fade in the
    /// interface, frameFlashManager every flash, AnimUpdateFrame the whole
    /// animation system.
    bool  visibleChain = false;
    bool  visible = false;      ///< visibleChain, and anchored somewhere
    /// The tree's visibilityRaises_ when markSubtreeHidden last walked this
    /// widget's subtree. Equal means nothing anywhere has turned visible
    /// since, so every descendant is still marked hidden and the walk can be
    /// skipped.
    uint64_t hiddenMarkedAt = 0;
    /// The interface has been told the frame is up (CSimpleFrame +0xe0): its
    /// OnShow has run and its OnHide not since. See WidgetTree::showNow.
    bool  toldShown = false;
    /// The nearest scroll frame above this one, or zero. Everything under a
    /// scroll frame is drawn clipped to it, which is what makes a window onto
    /// a taller child a window rather than a spill.
    uint32_t clipTo = 0;
    FrameStrata effStrata = FrameStrata::Medium;
    int   effLevel = 0;
};

/// A link drawn on screen this frame, and where it landed.
///
/// The runs carry the payload out of parseMarkup and the drawing pass is the
/// only place the rect is known, but the click arrives in the input pass - so
/// it is recorded here, where both sides already meet.
struct LinkRect {
    uint32_t    widget = 0;   ///< the font string the link was drawn in
    std::string link;         ///< "item:3299", "quest:1234:60"
    std::string text;         ///< its own text in the line, markup and all (WrapRun::linkText)
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
};

/// The width a font string was given (+0x54), which its lines are broken at where
/// they are counted (0x00483fa0): never that between its sides. 0 for none.
[[nodiscard]] inline float givenWidth(const Widget& w) {
    return w.wrapsToWidth || (!w.autoSized && w.width > 0.0f) ? w.width : 0.0f;
}

[[nodiscard]] inline Widget::TextLayout textLayout(const Widget& w) {
    return {.given = givenWidth(w), .spacing = w.lineSpacing, .wordWrap = w.wordWrap,
            .nonSpaceWrap = w.nonSpaceWrap, .indented = w.indentedWordWrap, .heightGiven = w.heightGiven};
}

/// What a font string's size comes of (0x00483f30, 0x00483fa0): its sides on both axes;
/// its left and right, and its own lines; a width it was given, and the lines that takes;
/// a width and a height; its own text.
enum class TextSizing : uint8_t { Held, BetweenSides, Paragraph, Box, OwnText };
[[nodiscard]] inline TextSizing textSizing(const Widget& w) {
    if (anchorsSpanAxis(w.anchors, true))
        return anchorsSpanAxis(w.anchors, false) ? TextSizing::Held : TextSizing::BetweenSides;
    if (givenWidth(w) <= 0.0f) return TextSizing::OwnText;
    return w.heightGiven ? TextSizing::Box : TextSizing::Paragraph;
}

/// What of a widget is drawn at a place of the draw order: the ground and the border of
/// a frame's backdrop have places of their own.
enum class DrawPart : uint8_t { Own, Ground, Border };

/// Whether two sizes are one to OnSizeChanged (0x0048fa20).
[[nodiscard]] inline bool sameSize(float wasW, float wasH, float w, float h) {
    return !(std::fabs(wasW - w) >= 1e-3f) && !(std::fabs(wasH - h) >= 1e-3f);
}

class WidgetTree {
public:
    WidgetTree();

    /// Back to a tree holding nothing but the screen and UIParent.
    ///
    /// create() appends; it never replaces. An interface loaded over one that
    /// is already built therefore leaves both in the tree, both laid out and
    /// both drawn - a doubled interface, with the second copy of every frame
    /// sitting exactly on the first. So anything that tears the Lua state down
    /// has to bring the tree down with it: the frames belong to the state that
    /// built them.
    ///
    /// The user scale survives. It is the player's own setting rather than
    /// anything the interface built, and dropping it to 1 here would resize
    /// every frame to a scale nobody chose until something set it back. The
    /// effective scale is derived from it at each layout, so it needs nothing.
    void reset();

    /// What the tree holds, for /mem: its widgets by kind and an estimate of
    /// their bytes - each Widget struct, its lists and strings, its chat
    /// messages and tooltip lines, and the tree's own indexes
    /// (core/memory_estimate.hpp). Walks every widget; for /mem only.
    struct MemoryUse {
        size_t frames = 0, textures = 0, fontStrings = 0;
        uint64_t bytes = 0;
    };
    [[nodiscard]] MemoryUse memoryUse() const;

    /// Links drawn this frame. Cleared at the start of each draw and refilled
    /// by it, so a link that stopped being drawn stops being clickable in the
    /// same frame rather than one later.
    void clearLinkRects() { linkRects_.clear(); }
    void addLinkRect(const LinkRect& r) { linkRects_.push_back(r); }
    /// Every link the last draw filed, for the harness to print: a link that
    /// cannot be clicked is either one that was never filed or one the hit test
    /// misses, and only the list itself tells the two apart.
    [[nodiscard]] const std::vector<LinkRect>& linkRects() const { return linkRects_; }
    /// The last link drawn under this point, which is the topmost - the draw
    /// order is back to front and later rects sit over earlier ones.
    [[nodiscard]] const LinkRect* linkAt(float x, float y) const {
        for (auto it = linkRects_.rbegin(); it != linkRects_.rend(); ++it) {
            if (x >= it->x0 && x <= it->x1 && y >= it->y0 && y <= it->y1) return &*it;
        }
        return nullptr;
    }

    /// The screen-sized root every unparented widget hangs from. WoW calls it
    /// UIParent and addons anchor to it by name constantly.
    [[nodiscard]] uint32_t root() const { return rootId_; }

    uint32_t create(WidgetKind kind, uint32_t parent, const std::string& name);
    Widget* get(uint32_t id);
    [[nodiscard]] const Widget* get(uint32_t id) const;
    [[nodiscard]] size_t size() const { return widgets_.size(); }

    /// Anchor helpers. clearPoints is SetPoint's implicit reset when a frame is
    /// re-anchored from scratch, and what SetAllPoints does before pinning both
    /// corners.
    void clearPoints(uint32_t id);

    /// Set a size, and have it read back before the next layout.
    ///
    /// FrameXML sizes things and measures them in the same breath: a container
    /// frame sets the height of each piece of its background art and then adds
    /// those heights up to size itself. Storing only the requested size and
    /// answering GetHeight from the last laid-out rect makes that sum the
    /// *previous* frame's numbers, so the art and the buttons inside it end up
    /// describing two different frames.
    void setWidth(uint32_t id, float width);
    void setHeight(uint32_t id, float height);

    /// Pin a frame where it currently sits, on one anchor to its parent.
    ///
    /// What StartMoving does before the cursor takes over: a frame anchored to
    /// something else cannot be dragged without the drag fighting the anchor,
    /// so the anchors are replaced by a single one describing where it is now.
    void pinToCurrentPosition(uint32_t id);
    /// Hung where it is at the one of the screen's nine points that its own is nearest to
    /// (0x0048a840), as a frame let go of after it was moved or sized.
    void placeNearest(uint32_t id);

    /// Shift every anchor by the same amount, which moves the frame.
    void nudge(uint32_t id, float dx, float dy);

    /// Raise() (0x004951a0): the window a frame is in - the nearest toplevel one,
    /// itself or above it; none, nothing - comes over all of its strata, where
    /// something shown covers it. The levels no frame of the strata has go first
    /// (0x00495060), so the window stands on the level after the highest. Frame:Raise(),
    /// a press in it and its coming up alike.
    void raise(uint32_t id);
    /// Whether a frame shown in its strata, none of those in it, is on its level
    /// or above and shares a place with it (0x00494d20).
    [[nodiscard]] bool occluded(uint32_t id) const;
    /// A frame's level, at once, and as much up or down for the frames in it
    /// that are in its strata (0x004910a0): up by 128 at most.
    void setFrameLevel(uint32_t id, int level);
    /// A frame's strata, at once, and that of every frame in it, whatever it was
    /// (0x00491020).
    void setFrameStrata(uint32_t id, FrameStrata strata);
    /// The level a frame in `parent` has where it set none: one over its
    /// parent's, and 0 for one with no parent, which here is in the screen
    /// (0x004911b0). UIParent is one of those, so all that is in it is at 1.
    [[nodiscard]] int levelIn(const Widget& parent) const { return parent.id == rootId_ ? 0 : parent.effLevel + 1; }

    /// The frame currently following the cursor, if any.
    ///
    /// StartMoving and StopMovingOrSizing are called from Lua, and the cursor
    /// is read by the input loop, so the two need somewhere to meet. It lives
    /// here beside the pressed and hovered frames rather than in the input
    /// loop, because that is what the bindings can already reach.
    [[nodiscard]] uint32_t movingWidget() const { return movingWid_; }
    void setMovingWidget(uint32_t id) { movingWid_ = id; }
    /// The frame a drag belongs to while its OnDragStart has run and not yet
    /// been stopped - what IsDragging asks after (0x0048eb70).
    [[nodiscard]] uint32_t draggedWidget() const { return draggedWid_; }
    void setDraggedWidget(uint32_t id) { draggedWid_ = id; }

    /// The frame a size grabber is dragging, and which corner it took hold of.
    ///
    /// Same arrangement as the moving frame above and for the same reason:
    /// StartSizing is called from Lua and the cursor is read by the input loop.
    /// The corner matters because dragging the left edge has to move the frame
    /// as well as resize it - its right edge must stay where it is.
    [[nodiscard]] uint32_t sizingWidget() const { return sizingWid_; }
    [[nodiscard]] const std::string& sizingPoint() const { return sizingPoint_; }
    void setSizingWidget(uint32_t id, const std::string& point) {
        sizingWid_ = id;
        sizingPoint_ = point;
    }

    /// Grow or shrink a frame being sized, by a cursor delta in interface
    /// units. Held inside SetMinResize/SetMaxResize.
    void resizeBy(uint32_t id, const std::string& point, float dx, float dy);
    void addPoint(uint32_t id, const Anchor& anchor);
    /// A region's points as GetPoint counts them (0x0049d950), by their names:
    /// TOPLEFT, TOP, TOPRIGHT, LEFT, CENTER, RIGHT, BOTTOMLEFT, BOTTOM,
    /// BOTTOMRIGHT, whenever each was set. The first for an index below 0, null
    /// past the last.
    [[nodiscard]] const Anchor* pointAt(uint32_t id, int index) const;
    /// Whether a region's rect can be worked out (0x00489230 after
    /// 0x00489de0): a frame with no points has none, and what is placed by it
    /// has none either.
    [[nodiscard]] bool placed(uint32_t id) const;
    /// A widget's alpha times that of every frame it is in (0x0049f900).
    [[nodiscard]] float effectiveAlpha(const Widget& w) const {
        float alpha = w.alpha;
        for (const Widget* p = w.parent != 0 ? get(w.parent) : nullptr; p;
             p = p->parent != 0 ? get(p->parent) : nullptr)
            alpha *= p->alpha;
        return alpha;
    }
    /// Whether a frame's attributes may be changed by anybody for the moment,
    /// its own flag or that of one it is in (0x0048ed30).
    [[nodiscard]] bool attributesAllowed(uint32_t id) const {
        for (const Widget* w = get(id); w; w = w->parent != 0 ? get(w->parent) : nullptr)
            if (w->attributesAllowed) return true;
        return false;
    }
    /// SetParent: the points stay where they are - by the region that was the
    /// parent, where they were set by the parent (0x004911b0 leaves them).
    void pinPoints(uint32_t id);
    void setAllPoints(uint32_t id, uint32_t relativeTo);

    /// Resolve every widget's rect and visibility for a screen of this size.
    /// Lays the tree out for a window of this many pixels.
    ///
    /// FrameXML's coordinates are not pixels. The interface is authored against
    /// a virtual screen 768 units tall - a 232x100 unit frame is meant to look
    /// the same size on every display - so the tree is laid out in those units
    /// and the renderer multiplies by the scale on the way to the screen.
    /// Treating them as pixels drew the whole interface at half size on a
    /// 1528-tall window and at double on a 384-tall one.
    void layout(float pixelW, float pixelH);

    /// What the display covers at each edge (a phone's notch and rounded
    /// corners, its home indicator), in the units layout() is given. UIParent
    /// keeps inside it, so the interface anchored to it is not under the
    /// notch; the screen itself, and what is parented to it, still fill
    /// everything. Zero on a desktop.
    void setSafeArea(float left, float right, float top, float bottom) {
        safeLeft_ = left; safeRight_ = right; safeTop_ = top; safeBottom_ = bottom;
    }

    /// Resolve one widget's rect now, if anything has moved since it was last
    /// resolved.
    ///
    /// Rects used to be answered only from the once-a-frame pass, so a frame
    /// anchored inside a handler measured as though it had never been placed -
    /// its own height sitting at the origin - until the next frame. The real
    /// client answers a measurement whenever it is asked, and the interface is
    /// written to that: the quest tracker anchors each objective line and then
    /// reads its bottom edge to know how tall the block grew, and every one
    /// came back zero, so the tracker concluded it had nothing to show and
    /// collapsed itself.
    ///
    /// Only what the answer depends on is resolved - the widget, what it is
    /// anchored to, and the parents of both - rather than the whole tree. The
    /// interface anchors a row and measures it in the same breath, so a
    /// whole-tree pass per measurement turned one tracker update into hundreds
    /// of them: correct, and about five milliseconds each.
    ///
    /// Free when nothing has moved: each widget records the generation it was
    /// resolved in, and a repeat asks nothing.
    void resolveWidget(uint32_t id);
    /// Who measures a tooltip's lines (the renderer, which has the fonts), and a
    /// tooltip measured now: what it is filled with it is sized for at once
    /// (0x0061caf0), not with the next frame.
    void setTooltipSizer(std::function<void(Widget&)> sizer) { tooltipSizer_ = std::move(sizer); }
    /// A texture sized by its picture as soon as it is asked, not with the next frame.
    void sizeTexture(uint32_t id);
    void setTextureSizer(std::function<void(Widget&)> sizer) { textureSizer_ = std::move(sizer); }
    /// The size of a picture, as its file has it; false for none.
    [[nodiscard]] bool pictureSize(const std::string& path, float& width, float& height) const {
        return !path.empty() && pictureSizer_ && pictureSizer_(path, width, height);
    }
    void setPictureSizer(std::function<bool(const std::string&, float&, float&)> sizer) { pictureSizer_ = std::move(sizer); }
    [[nodiscard]] bool hasTooltipSizer() const { return static_cast<bool>(tooltipSizer_); }
    void sizeTooltip(uint32_t id);

    /// How far a scroll child's contents actually reach, in interface units.
    ///
    /// A scroll child is very often smaller than what is inside it, because
    /// nothing in the interface resizes it - the client does. The talent tree
    /// is the plainest case: PlayerTalentFrameScrollChildFrame declares 320x50
    /// and holds eleven rows of talents 63 apart, and no line of FrameXML ever
    /// gives it a height. Taking the declared 50 meant a scroll range of zero
    /// and a tree that could not be scrolled at all.
    ///
    /// Never smaller than the child's own rect, so a frame that does set its
    /// own height (a HybridScrollFrame sets it from its rows) keeps it.
    /// Hidden frames do not count: a pool of buttons parked out of the way is
    /// not content, and counting it scrolls into empty space. A SimpleHTML's
    /// text counts from its top down (htmlTextHeight).
    void scrollContentExtent(uint32_t childId, float& outW, float& outH);

    /// Something moved, resized or changed parent - every rect is stale.
    void markLayoutDirty() {
        ++layoutGeneration_;
        ++placedKey_;
    }

    /// Whether a widget is protected either way 0x00489bb0 answers: explicitly
    /// (Widget::protectedFrame, +0x60 0x10000) or implicitly (0x20000) - a frame
    /// with a protected child frame (0x00491350, CSimpleFrame's vtable +0x10),
    /// or a region a protected one is anchored to (0x00489b50 over the
    /// dependents 0x00489c30 records), each protected either way in turn.
    /// Worked out for the whole tree at once and kept until anything moves, is
    /// made, changes parent or is made protected (noteProtected).
    [[nodiscard]] bool frameProtected(uint32_t id) const;
    void noteProtected() { ++protectedKey_; }

    /// Whether an id names a widget. The marks below take ids from Lua, and a
    /// set grows to hold whatever it is given - a stray huge number would be
    /// half a gigabyte of bits.
    [[nodiscard]] bool isWidgetId(uint32_t id) const {
        return id != 0 && id < widgets_.size();
    }

    // ── What changed since the per-frame passes last looked ─────────────────
    //
    // Each of these passes used to walk all 28,000 widgets every frame to find
    // the handful that had anything to do. They now read a set of ids instead,
    // and everything that can change the answer for a widget puts it in the
    // set. Putting a widget in that has nothing to do is harmless - each pass
    // asks the same question of it the walk did, and gets "nothing" - so the
    // rule is to mark generously and never to miss.

    /// A label or texture whose size may need measuring again: its text,
    /// face, font height, anchors, declared size, texture, wrap flags or
    /// button role changed. The tree's own setters mark this; Lua bindings
    /// that write those fields directly must call it. See
    /// WidgetRenderer::sizeArtAndText.
    void markMeasureDirty(uint32_t id) { if (isWidgetId(id)) measureDirty_.set(id); }
    /// Every widget, for a change that is not any one widget's - a face
    /// registered late, a different default font size.
    void markAllMeasureDirty() {
        for (uint32_t id = 1; id < widgets_.size(); ++id) measureDirty_.set(id);
    }
    /// The next widget at or above `from` waiting to be measured, taken off
    /// the list; zero when there are no more.
    uint32_t takeMeasureDirty(uint32_t from) { return measureDirty_.takeFrom(from); }

    /// A widget whose `visible` may differ from what the interface was last
    /// told, set wherever either changes; read by LuaEngine::updateVisibility.
    /// Whether the frame is shown now, and every ancestor with it - by the
    /// flags Show and Hide set, not by the last layout's visibleChain, which
    /// knows nothing of a Hide() since.
    [[nodiscard]] bool shownNow(uint32_t id) const;
    /// Whether the frame's OnUpdate runs in this pass: up as the last layout
    /// left it, and not hidden since. The client runs none for a frame the
    /// moment Hide() has been called on it or on one it is in (its update is
    /// taken off the list by the Hide itself), so one hidden by an event of
    /// this frame, its state let go with it, is not asked once more.
    [[nodiscard]] bool runsOnUpdate(uint32_t id) const {
        const Widget* w = get(id);
        return w && w->visibleChain && shownNow(id);
    }
    /// A frame just made: shown with the frame it is in, its handlers not told
    /// - it has none yet (0x004922f0 -> 0x004911b0).
    void noteMade(uint32_t id) {
        if (Widget* w = get(id); w && w->kind == WidgetKind::Frame) w->toldShown = shownNow(id);
    }
    /// One whose OnShow is owed until updateVisibility tells it.
    void noteUntold(uint32_t id) {
        if (Widget* w = get(id); w && w->kind == WidgetKind::Frame) {
            w->toldShown = false;
            markVisibilityPending(id);
        }
    }
    /// What comes up with a frame just shown (0x004918f0): the shown frames in
    /// it, in their order, and then the frame - `tell` runs the OnShow of each
    /// once it and those over it are marked up, and nothing is told twice.
    template <typename Tell>
    void showNow(uint32_t id, const Tell& tell) {
        if (const Widget* w = get(id); w && w->kind == WidgetKind::Frame && shownNow(id)) comeUp(id, tell);
    }
    /// What goes with a frame just hidden (0x00491830): those in it that were
    /// up, in their order, and then the frame, its OnHide after theirs.
    template <typename Tell>
    void hideNow(uint32_t id, const Tell& tell) {
        Widget* w = get(id);
        if (!w || w->kind != WidgetKind::Frame) return;
        const bool was = w->toldShown;
        w->toldShown = false;
        markVisibilityPending(id);
        for (size_t i = 0; (w = get(id)) != nullptr && i < w->children.size(); ++i) {
            const uint32_t child = w->children[i];
            if (const Widget* in = get(child); in && in->shown) hideNow(child, tell);
        }
        if (was) tell(id);
    }

private:
    /// The levels of a strata without gaps (0x00495060); how many there are.
    int compactLevels(FrameStrata strata);
    std::function<void(Widget&)> tooltipSizer_;
    std::function<void(Widget&)> textureSizer_;
    std::function<bool(const std::string&, float&, float&)> pictureSizer_;

    template <typename Tell>
    void comeUp(uint32_t id, const Tell& tell) {
        Widget* w = get(id);
        if (!w || w->kind != WidgetKind::Frame || !w->shown || w->toldShown) return;
        w->toldShown = true;
        markVisibilityPending(id);
        // A handler may hide what it is in: what has not come up by then does
        // not. Those it makes are shown, and told, as they are made.
        for (size_t i = 0; (w = get(id)) != nullptr && w->toldShown && i < w->children.size(); ++i)
            comeUp(w->children[i], tell);
        // 0x004918f0: a toplevel frame that comes up comes to the front, once
        // what is in it is up and before its OnShow.
        if ((w = get(id)) != nullptr && w->toldShown && w->topLevel) raise(id);
        tell(id);
    }

public:
    void markVisibilityPending(uint32_t id) { if (isWidgetId(id)) visibilityPending_.set(id); }
    uint32_t takeVisibilityPending(uint32_t from) { return visibilityPending_.takeFrom(from); }

    /// A widget whose rect may have changed size since OnSizeChanged was last
    /// considered for it, or that has never been considered. Read by
    /// LuaEngine::updateSizeChanges.
    void markResizePending(uint32_t id) { if (isWidgetId(id)) resizePending_.set(id); }
    uint32_t takeResizePending(uint32_t from) { return resizePending_.takeFrom(from); }

    /// Pixels per interface unit, from the last layout.
    /// How many pixels one interface unit is worth, after the player's own
    /// scale. Everything that converts between units and pixels uses this, so
    /// hit testing and drawing stay in step.
    [[nodiscard]] float uiScale() const { return uiScale_; }

    /// The player's UI Scale, as WoW's video options mean it.
    ///
    /// One is the size the screen's height alone would give. Below one the
    /// interface is smaller and there is more room, which is what the slider
    /// was originally for.
    ///
    /// The ceiling is 2.0, a user decision (2026-12-03) beyond Blizzard's own
    /// 1.0. Above kFitUserScale the interface's canvas (kInterfaceHeight /
    /// userScale_, 384 units at 2) is shorter than the 600 the shipped frames
    /// are authored for, so tall FrameXML frames may reach past the screen;
    /// WoWee's own settings window is drawn apart from this scale and stays
    /// usable to set it back.
    ///
    /// On a screen narrower than 4:3 the chosen scale is held to three
    /// quarters of the screen's aspect (0x00518b60 as uiScale is set,
    /// 0x005237e0 as useUiScale is, 0x005240e0 as the screen changes), so the
    /// chosen value is kept and capped again for each screen size.
    void setUserScale(float scale) {
        scaledByScript_ = false;
        // A scale the player chose, which the default no longer overrides.
        userScaleIsDefault_ = false;
        chosenUserScale_ = scale;
        scale = narrowAspectCap(scale, lastPixelW_, lastPixelH_);
        const float clamped = scale < 0.64f ? 0.64f
                            : (scale > kMaxUserScale ? kMaxUserScale : scale);
        // 0x00513240 raises UPDATE_FLOATING_CHAT_WINDOWS whenever it sets the
        // scale, changed or not.
        floatingChatUpdateDue_ = true;
        if (clamped == userScale_) return;
        userScale_ = clamped;
        rescaled();
    }
    [[nodiscard]] float userScale() const { return userScale_; }

    /// The player's scale is UIParent's and of what is below it (0x00513240 -> 0x0048f580). The
    /// rects are all in UIParent's units, so a scale here is so many of those: UIParent's own is
    /// 1, and a frame without a parent - the WorldFrame - is larger by as much as UIParent is
    /// smaller. This is a widget's effective scale as the client counts it, in which a frame
    /// without a parent has its own and the screen is 768 high.
    [[nodiscard]] float trueScale(const Widget& w) const { return w.effScale * userScale_; }
    /// A frame's own scale (0x0048f580's +0x78): UIParent's is the player's.
    [[nodiscard]] float ownScale(const Widget& w) const {
        return w.ofPlayersScale || w.id == uiParentId_ ? userScale_ : w.scale;
    }
    /// UIParent:SetScale: until the player's scale or the screen sets it again.
    void setParentScale(float scale) {
        if (!(scale > 0.0f)) return;
        if (!scaledByScript_) playerScale_ = userScale_;
        scaledByScript_ = true;
        if (scale == userScale_) return;
        userScale_ = scale;
        rescaled();
    }
    /// What the player's scale comes to, whatever a script has set.
    [[nodiscard]] float playerScale() const { return scaledByScript_ ? playerScale_ : userScale_; }

    /// Back to the scale the interface has while the player has not chosen
    /// one - "Use UI Scale" turned off. On a desktop the client's own default
    /// for the screen (defaultUserScale); with fitScaleByDefault, the largest
    /// the frames fit at. Worked out again at every layout.
    void useDefaultUserScale() {
        scaledByScript_ = false;
        userScaleIsDefault_ = true;
        floatingChatUpdateDue_ = true;   // 0x0051fb80 raises it too
        if (lastPixelW_ > 0.0f && lastPixelH_ > 0.0f) applyDefaultUserScale(lastPixelW_, lastPixelH_);
        rescaled();
    }

    /// The UI scale the client gives a screen while "Use UI Scale" is off
    /// (0x0051fb80): 1 up to 768 pixels high, else 768 / height; on a screen
    /// narrower than 4:3 no more than three quarters of its aspect; and never
    /// below 0.9 (nor 0.64).
    /// The client's cap for a screen narrower than 4:3 (aspect * 3 < 4):
    /// a scale at or above three quarters of the aspect becomes exactly that
    /// (0x00518b60, 0x005237e0, 0x005240e0, 0x0051fb80). Unknown screen
    /// sizes leave it alone.
    [[nodiscard]] static float narrowAspectCap(float scale, float pixelW, float pixelH) {
        if (pixelW <= 0.0f || pixelH <= 0.0f) return scale;
        const float aspect = pixelW / pixelH;
        if (aspect * 3.0f < 4.0f && aspect * 0.75f <= scale) return aspect * 0.75f;
        return scale;
    }
    [[nodiscard]] static float defaultUserScale(float pixelW, float pixelH) {
        if (pixelW <= 0.0f || pixelH <= 0.0f) return 1.0f;
        const float aspect = pixelW / pixelH;
        float s = pixelH < 769.0f ? 1.0f : 768.0f / pixelH;
        if (aspect * 3.0f < 4.0f && aspect * 0.75f <= s) s = aspect * 0.75f;
        if (s <= 0.9f) s = 0.9f;
        if (s <= 0.64f) s = 0.64f;
        return s;
    }

    /// Whether a new screen size raises DISPLAY_SIZE_CHANGED (0x005240e0, its
    /// only raise): not while "Use UI Scale" is on and the chosen scale,
    /// capped for that screen, is at least 0.64 - then the client only sets
    /// the scale again (0x00513240) and returns.
    [[nodiscard]] bool screenChangeSaysDisplaySize(float pixelW, float pixelH) const {
        return userScaleIsDefault_ || narrowAspectCap(chosenUserScale_, pixelW, pixelH) < 0.64f;
    }

    /// Whether UPDATE_FLOATING_CHAT_WINDOWS is due: the scale was set, or the
    /// screen changed size (0x00513240, 0x0051fb80). Taken once.
    bool takeFloatingChatUpdateDue() {
        const bool due = floatingChatUpdateDue_;
        floatingChatUpdateDue_ = false;
        return due;
    }

    /// Whether the default scale is the largest the frames fit at rather than
    /// 1. A phone shows the interface's 768 units in a few inches of height,
    /// where 1 reads small, so a phone or tablet starts at the ceiling the
    /// frames allow: kFitUserScale on a whole screen, less where the safe area
    /// takes height or width away. A UI Scale the player saved still wins.
    void setFitScaleByDefault(bool fit) {
        if (fitScaleByDefault_ == fit) return;
        fitScaleByDefault_ = fit;
        if (!fit && userScaleIsDefault_) {
            userScale_ = (lastPixelW_ > 0.0f && lastPixelH_ > 0.0f)
                             ? defaultUserScale(lastPixelW_, lastPixelH_) : 1.0f;
        }
        markLayoutDirty();
    }
    [[nodiscard]] bool fitScaleByDefault() const { return fitScaleByDefault_; }

    /// The largest UI Scale at which UIParent - the screen less the safe
    /// area's insets, all in pixels - still holds kMinLayoutWidth by
    /// kMinLayoutHeight units, within the slider's range.
    [[nodiscard]] static float fitUserScale(float pixelW, float pixelH, float insetLeft,
                                            float insetRight, float insetTop, float insetBottom) {
        if (pixelW <= 0.0f || pixelH <= 0.0f) return 1.0f;
        // UIParent is (pixels less insets) / uiScale units, and uiScale is
        // pixelH / kInterfaceHeight * the user's scale.
        const float usableW = pixelW - insetLeft - insetRight;
        const float usableH = pixelH - insetTop - insetBottom;
        const float byHeight = kInterfaceHeight * usableH / (pixelH * kMinLayoutHeight);
        const float byWidth = kInterfaceHeight * usableW / (pixelH * kMinLayoutWidth);
        float s = byHeight < byWidth ? byHeight : byWidth;
        if (s > kFitUserScale) s = kFitUserScale;
        if (s < kMinUserScale) s = kMinUserScale;
        return s;
    }

    /// The canvas height the interface lays out in. The scale a screen of a
    /// given pixel height gets is pixelHeight / this, times the user's own.
    static constexpr float kInterfaceHeight = 768.0f;
    /// The shortest layout the shipped frames still fit in: the 600 of an
    /// 800x600 screen, which is the smallest the interface was authored for.
    static constexpr float kMinLayoutHeight = 600.0f;
    /// And the 800 across of that screen.
    static constexpr float kMinLayoutWidth = 800.0f;
    /// The slider's floor, Blizzard's own.
    static constexpr float kMinUserScale = 0.64f;
    /// How far up the interface can be scaled before its own frames stop
    /// fitting on a whole screen (768 / 600): the most a phone starts at.
    static constexpr float kFitUserScale = kInterfaceHeight / kMinLayoutHeight;
    /// The slider's ceiling, the user's (2026-12-03). See setUserScale.
    static constexpr float kMaxUserScale = 2.0f;

    /// The screen-filling frame everything else hangs off.
    [[nodiscard]] uint32_t rootId() const { return rootId_; }
    /// UIParent, which is the root's one child at startup and the parent of
    /// nearly everything. Distinct from rootId() - see the note there.
    [[nodiscard]] uint32_t uiParentId() const { return uiParentId_; }

    /// Records a frame as a scroll frame, and keeps the list of them. Walking
    /// every widget each frame to find a handful is the kind of cost that does
    /// not show up until the interface is large, which it now is.
    /// Move a frame under a different parent.
    ///
    /// SetParent wrote a field on the Lua table and nothing else, so GetParent
    /// answered the new parent while the frame went on being laid out, clipped
    /// and shown or hidden by the old one. QuestInfo reparents every element of
    /// a quest into either the quest giver's panel or the quest log's scroll
    /// child on each display, and the consolidated buff container moves buffs
    /// in and out of itself, so both were placing frames that stayed where they
    /// were.
    ///
    /// Everything inherited - visibility, clipping, strata, level, scale - is
    /// resolved from the parent during layout, so this only has to fix the link
    /// and the two children lists.
    void setParent(uint32_t id, uint32_t newParent);

    void markScrollFrame(uint32_t id);

    /// Remember that a texture is meant to show the player's portrait.
    ///
    /// SetPortraitTexture names the texture to fill, and the handle it should
    /// be filled with is rebuilt whenever the portrait's render target is -
    /// so the assignment has to happen every frame rather than once here. A
    /// list, for the same reason scroll frames are a list: the alternative is
    /// scanning every widget in the tree for a flag, every frame.
    /// Claim this texture for a unit, dropping any claim another unit had on
    /// it. One at a time is the whole point: TargetFrame's portrait is asked
    /// for "target" and for "player" in turn, as the player targets themselves
    /// and then something else, and a texture left on two lists is handed two
    /// faces a frame and keeps whichever was written last.
    ///
    /// An empty unit releases it. Releasing clears the handle too - dropping
    /// off a list only stops the updates, and the last face would stay.
    void setPortraitUnit(uint32_t id, const std::string& unit);
    /// The model frames given a model file, for the frame loop to draw.
    void setModelFile(uint32_t id, const std::string& file);
    [[nodiscard]] const std::set<uint32_t>& modelFileFrames() const { return modelFileFrames_; }
    /// The model frames that show a unit or a creature.
    [[nodiscard]] const std::set<uint32_t>& unitModelFrames() const { return unitModelFrames_; }
    /// A PlayerModel is to show a copy of a unit (0x005977e0): what was tried
    /// on it or taken off goes with its old one.
    void showModelUnit(uint32_t id, uint64_t guid);
    /// RefreshUnit, Dress: its unit again, where it has one.
    void refreshModelUnit(uint32_t id);
    /// A creature, by its entry (0x00597960); none with 0.
    void showModelCreature(uint32_t id, uint32_t entry);
    /// ClearModel (0x00960620): nothing, for now.
    void clearModel(uint32_t id);
    /// A model frame comes into view: its unit or its creature anew
    /// (0x00597870). It goes: no model (0x00597210).
    void modelFrameVisible(uint32_t id, bool visible);
    /// Every texture claimed for this unit, or an empty list.
    [[nodiscard]] const std::vector<uint32_t>& portraitsFor(const std::string& unit) const;
    /// Every claim there is a texture for.
    [[nodiscard]] std::vector<std::string> portraitClaims() const;

    /// What the mouse is doing, so state art can be chosen. The engine owns
    /// this - it is the only thing that knows what is under the cursor and
    /// what is being held - and the tree needs it to decide which of a
    /// button's textures to draw.
    void setInteraction(uint32_t hovered) { hoveredId_ = hovered; }
    /// Which frame the cursor is over, for anything that draws differently
    /// under it - a button's label lightens in WoW, and that is a font object
    /// the template names rather than a colour the renderer invents.
    [[nodiscard]] uint32_t hoveredWidget() const { return hoveredId_; }

    /// Record which frame a tooltip is describing, so it can be taken away
    /// with it. See hideOrphanedTooltips.
    void setTooltipOwner(uint32_t tooltipId, uint32_t ownerId);
    /// Put each shown tooltip anchored to the cursor at the cursor, which the
    /// client does on every update (0x0061b2e0): ANCHOR_CURSOR by its bottom,
    /// ANCHOR_CURSOR_RIGHT by its bottom-left plus its offsets. `x` and `y`
    /// are the cursor in tree space.
    void followCursorTooltips(float x, float y);
    /// Hide any tooltip whose owner has stopped being visible.
    ///
    /// A tooltip is hidden by its owner's OnLeave, and a frame that is hidden
    /// while the cursor is on it never gets one - the loot window closing on
    /// the last item is exactly that, and its item description stayed on
    /// screen with nothing under it. Checked once a frame rather than fixed at
    /// each of the places a panel can close, because every one of them is the
    /// same omission and new ones would arrive with the same bug.
    void hideOrphanedTooltips();
    [[nodiscard]] const std::vector<uint32_t>& scrollFrames() const { return scrollFrames_; }
    /// Makes a frame a Cooldown. The client's own update runs on every one
    /// that is visible (tickCooldowns in lua_engine.cpp).
    void markCooldownFrame(uint32_t id);
    [[nodiscard]] const std::vector<uint32_t>& cooldownFrames() const { return cooldownFrames_; }
    [[nodiscard]] const std::vector<uint32_t>& playerPortraits() const { return portraitsFor("player"); }

    /// The widget published under this name, or null. Names are unique in
    /// FrameXML by convention, and the last one to claim a name wins, which is
    /// what a lookup by name means there too.
    Widget* findByName(std::string_view name);
    [[nodiscard]] const Widget* findByName(std::string_view name) const;

    /// The height the interface is authored against. Blizzard's own number.

    /// The frame under a point, or 0. Topmost wins, by the same ordering that
    /// decides what draws over what - so whatever the player can see on top is
    /// what they click. Regions are never hit: in WoW a texture is not a mouse
    /// target, its frame is.
    [[nodiscard]] uint32_t hitTest(float x, float y) const;

    /// The same, for the mouse wheel, which frames may take without taking the
    /// mouse. EnableMouseWheel and EnableMouse are separate in WoW and
    /// UIPanelScrollFrameTemplate asks for only the first - it declares
    /// OnMouseWheel and never enables the mouse. Asking the plain hit test
    /// meant no scroll frame in the interface was ever found under the cursor,
    /// so the wheel fell through to the camera and nothing scrolled. All of
    /// them, the topmost first: the wheel goes down the list until one takes
    /// it (0x00494890), and a frame that takes only the mouse is not in it.
    [[nodiscard]] std::vector<uint32_t> wheelFramesAt(float x, float y) const;

    /// Widgets to draw, in the order to draw them. Only those that resolved to a
    /// visible, non-empty rect. Valid until the next layout().
    [[nodiscard]] const std::vector<const Widget*>& drawOrder() const { return drawOrder_; }
    /// What of the widget at a place of the draw order is drawn there.
    [[nodiscard]] DrawPart drawPart(size_t at) const { return drawParts_[at]; }

private:
    /// Every frame under the cursor that takes the mouse, or the wheel.
    void framesAt(float x, float y, bool forWheel, const std::function<void(const Widget&)>& take) const;
    std::vector<LinkRect> linkRects_;
    void layoutWidget(uint32_t id, float screenW, float screenH);
    /// Clear the drawing and running flags under a hidden frame without
    /// placing any of it. See layoutWidget.
    void markSubtreeHidden(uint32_t id);
    /// The same, without descending into the children. What a single-widget
    /// resolve needs, and the body of the recursive one.
    void layoutWidgetSelf(uint32_t id, float screenW, float screenH);
    /// Resolve a widget after whatever its rect is measured from.
    void resolveChain(uint32_t id, float screenW, float screenH, int& depth);

    /// Bumped whenever anything moves. A widget resolved in this generation
    /// needs no further work; one from an older generation is stale.
    uint64_t layoutGeneration_ = 1;
    uint64_t protectedKey_ = 1;
    mutable uint64_t protectedMarksGeneration_ = 0;
    mutable uint64_t protectedMarksKey_ = 0;
    mutable std::vector<uint8_t> protectedMarks_;
    /// placed() as the layout asks it, of each widget once until something moves.
    [[nodiscard]] bool placedOnce(uint32_t id, int depth = 0);
    [[nodiscard]] bool placedBy(const Widget& w, const std::function<bool(uint32_t)>& other) const;
    uint64_t placedKey_ = 1;
    // What the last full pass cost and whether it needed to run. Read by the
    // frame profile; see WidgetTree::layout.
    double lastWalkMs_ = 0.0;
    double lastDrawOrderMs_ = 0.0;
    uint64_t generationAtLastPass_ = 0;
    uint64_t cleanPasses_ = 0;
    uint64_t totalPasses_ = 0;
    uint32_t visibleThisPass_ = 0;
    /// Bumped whenever a widget's visibleChain or visible goes from false to
    /// true, or a widget changes parent. Only those can leave a descendant of
    /// a hidden frame marked visible, so while it holds still a hidden
    /// subtree that has been marked once stays marked.
    uint64_t visibilityRaises_ = 1;
    uint32_t lastVisibleCount_ = 0;
    /// See markMeasureDirty, markVisibilityPending and markResizePending.
    IdBits measureDirty_;
    IdBits visibilityPending_;
    IdBits resizePending_;
    /// Every widget that has been `visible` since collectDrawOrder last saw it
    /// hidden: a superset of the visible ones, kept so the draw order is
    /// collected from a few hundred widgets rather than from all of them. Set
    /// wherever `visible` becomes true, and trimmed by collectDrawOrder.
    IdBits mayBeVisible_;
    /// Write `visible`, keeping the sets above in step with it.
    void setVisible(Widget& w, bool visible) {
        if (w.visible == visible) return;
        w.visible = visible;
        visibilityPending_.set(w.id);
        if (visible) mayBeVisible_.set(w.id);
    }

public:
    /// The anchor walk and the draw-order collection of the last full pass,
    /// and how many passes since the last reset had nothing to do.
    [[nodiscard]] double lastWalkMs() const { return lastWalkMs_; }
    [[nodiscard]] double lastDrawOrderMs() const { return lastDrawOrderMs_; }
    [[nodiscard]] uint64_t cleanPasses() const { return cleanPasses_; }
    /// The next id at or after `from` that may be visible (mayBeVisible_), or
    /// 0: every visible widget is among them, so a pass that wants only the
    /// visible ones walks a few hundred ids instead of all 28,000 widgets.
    [[nodiscard]] uint32_t nextMaybeVisible(uint32_t from) const {
        return mayBeVisible_.nextFrom(from);
    }
    [[nodiscard]] uint64_t totalPasses() const { return totalPasses_; }
    /// How many widgets the last full pass placed that were actually visible.
    [[nodiscard]] uint32_t lastVisibleCount() const { return lastVisibleCount_; }
    void resetPassCounts() { cleanPasses_ = 0; totalPasses_ = 0; }

private:

    /// The size the last full pass ran at, so an on-demand one can match it.
    float lastPixelW_ = 0.0f;
    float lastPixelH_ = 0.0f;
    /// layout() moves widgets, and moving a widget raises the flag. Without
    /// this an on-demand pass would leave the tree dirty and every rect read
    /// after it would run another one.
    bool  layingOut_ = false;
    void collectDrawOrder();

public:
    /// The screen the tree will lay out against, before it has laid out once.
    ///
    /// Reads of a frame's rect resolve on demand, and that resolution needs a
    /// screen to solve against - so before the first full pass every rect read
    /// answers zero. The interface reads its own rects while it loads:
    /// FCF_UpdateButtonSide positions a chat window, asks how far its left edge
    /// is from the screen's, and puts the scroll buttons on the side with more
    /// room. Answering zero there put them on the right of every chat window,
    /// where the window's own background then ran a button's width past the
    /// input box below it.
    ///
    /// The size is the window's, which the client knows before it loads
    /// anything - not a guess. The next full pass overwrites both values as it
    /// always did.
    void noteScreenSize(float pixelW, float pixelH);
    /// The screen's rect, and UIParent's in it, from the size last noted.
    void placeScreen();

private:

    /// A deque, not a vector, because get() hands out a pointer into this and
    /// create() grows it. A vector reallocates, and any pointer taken before a
    /// create would dangle after one - a use-after-free waiting on the first
    /// caller that holds a Widget* across creating a child. A deque keeps
    /// references valid when it grows, which is the guarantee this needs.
    float uiScale_ = 1.0f;
    float userScale_ = 1.0f;
    bool scaledByScript_ = false;   // UIParent:SetScale
    float playerScale_ = 1.0f;      // the scale that took the place of
    /// Another scale: the screen and UIParent are of it at once, and every rect is stale.
    void rescaled();
    /// No UI Scale chosen: the default applies (see useDefaultUserScale).
    bool userScaleIsDefault_ = true;
    /// The uiScale the player chose, before the narrow-screen cap.
    float chosenUserScale_ = 1.0f;
#ifdef WOWEE_MOBILE
    bool fitScaleByDefault_ = true;
#else
    bool fitScaleByDefault_ = false;
#endif
    /// The default scale for this screen and safe area, when it applies.
    void applyDefaultUserScale(float pixelW, float pixelH) {
        if (scaledByScript_) return;
        if (!userScaleIsDefault_) {
            // The chosen scale, capped again for this screen (0x005240e0).
            const float s = narrowAspectCap(chosenUserScale_, pixelW, pixelH);
            userScale_ = s < 0.64f ? 0.64f : (s > kMaxUserScale ? kMaxUserScale : s);
            return;
        }
        userScale_ = fitScaleByDefault_
            ? fitUserScale(pixelW, pixelH, safeLeft_, safeRight_, safeTop_, safeBottom_)
            : defaultUserScale(pixelW, pixelH);
    }
    bool floatingChatUpdateDue_ = false;
    float safeLeft_ = 0.0f, safeRight_ = 0.0f, safeTop_ = 0.0f, safeBottom_ = 0.0f;
    std::vector<uint32_t> scrollFrames_;
    std::vector<uint32_t> cooldownFrames_;
    /// Which unit each portrait texture is showing, and the reverse. Two maps
    /// rather than one because both questions are asked every frame: the draw
    /// loop wants every texture for a unit, and a claim wants the unit a
    /// texture already had so it can be released from it.
    std::map<std::string, std::vector<uint32_t>> portraitsByUnit_;
    std::map<uint32_t, std::string> portraitUnitOf_;
    std::set<uint32_t> modelFileFrames_;
    std::set<uint32_t> unitModelFrames_;
    /// What the frame shows is another: its own frames' list follows, and for
    /// a PlayerModel the camera it comes with (0x005974a0).
    void setModelSource(Widget& w, Widget::ModelSource source);
    uint32_t hoveredId_ = 0;
    /// Tooltips that have been given an owner, so the check is over a handful
    /// of frames rather than every widget in the tree.
    std::vector<uint32_t> ownedTooltips_;

    /// Whether a state texture should be drawn given what the mouse is doing.
    [[nodiscard]] bool buttonArtVisible(const Widget& w) const;
    /// The owner has a state picture of its own of this kind.
    [[nodiscard]] bool hasButtonArt(const Widget& owner, ButtonArt kind) const;
    std::deque<Widget> widgets_;   ///< Index 0 is a placeholder; id == index.
    /// What findByName last answered for a name, and how far up widgets_ it
    /// had looked: the next lookup reads only the widgets made since. The
    /// application asks every frame for frames a load-on-demand addon has
    /// not made yet (the inspect frame, the dressing rooms), and each miss
    /// was a string compare against all 28,000 widgets.
    struct NameMemo {
        uint32_t id = 0;       ///< 0 when nothing had the name
        size_t scanned = 0;    ///< widgets_ below this were looked at
    };
    std::map<std::string, NameMemo, std::less<>> nameMemo_;
    /// The screen itself, above UIParent. Everything FrameXML draws hangs off
    /// UIParent, but not quite everything: a frame declared at XML top level
    /// with no parent of its own is parentless in WoW, and that is load
    /// bearing. Opening the world map runs UIParent:Hide() and then shows the
    /// map - so if the map is a child of UIParent it goes down with the rest
    /// of the interface and nothing is left on screen. Dropdowns, tooltips and
    /// the cinematic frame have to outlive the same call.
    uint32_t rootId_ = 0;
    uint32_t uiParentId_ = 0;
    uint32_t movingWid_ = 0;
    uint32_t draggedWid_ = 0;
    uint32_t sizingWid_ = 0;
    std::string sizingPoint_;
    uint32_t nextOrder_ = 1;
    std::vector<const Widget*> drawOrder_;
    std::vector<DrawPart> drawParts_;
    std::vector<std::pair<const Widget*, DrawPart>> drawEntries_;   ///< to sort
};

/// Hue-saturation-value to red-green-blue and back, with hue in turns rather
/// than degrees because everything that reads it here is an angle around a
/// wheel or a fraction of one.
///
/// Free functions beside the tree rather than inside the picker, because three
/// places need them and they are the sort of arithmetic that gets written
/// slightly differently each time it is written again: the binding converting
/// a colour it was handed, the renderer drawing every hue into the wheel, and
/// the input mapping a cursor back onto it.
void hsvToRgb(const float hsv[3], float rgb[3]);
void rgbToHsv(const float rgb[3], float hsv[3]);

} // namespace ui
} // namespace wowee
