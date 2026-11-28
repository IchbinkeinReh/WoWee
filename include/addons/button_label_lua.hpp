#pragma once

// A button's label and the font it is drawn in, kept the way CSimpleButton
// keeps them.
//
// wow.exe reads a button's <NormalFont>, <HighlightFont> and <DisabledFont>
// into three fields while it walks the button's children (0x0096fed0) and
// only then hands the <ButtonText> to SetFontString (0x0096f7b0). That puts
// the label on the button and runs the state update (0x0096f4a0), which gives
// it the font of the state the button is in. So the font reaches the label
// whatever order the XML names them in, and a label set later - from Lua, or
// from an instance whose template named the font - gets it too.
//
// SetFontString also places a label that has no anchors of its own, at the
// left, the right or the middle of the button by the normal font's
// justification: UIMenuButtonTemplate names GameFontNormalLeft and no anchors,
// and its "Say" sits against the left edge.
//
// SetNormalFontObject is the C binding (lua_Frame_SetNormalFontObject), as are
// its two siblings. Each keeps its font on the button and gives the label the
// button already has that of its state; this is the other half. Run with __WoweeFrameMT defined, after
// the block that installs the rest of the button methods.
//
// SetText makes a button without a label one; GetFontString answers none
// (0x009778e0).

namespace wowee::addons {

inline constexpr const char* kButtonLabelLua = R"LUA(
local mt = __WoweeFrameMT

-- Where a label with no anchors goes: the point its button's normal font
-- justifies to, the middle when it says nothing.
local function labelPoint(font)
    local justify = type(font) == 'table' and rawget(font, 'justifyH')
    if justify == 'LEFT' or justify == 'RIGHT' then return justify end
    return 'CENTER'
end

-- 0x00977450: the normal font (+0x2b0) through 0x004a38f0, and no value
-- at all without one.
function mt:GetNormalFontObject()
    local font = self.__normalFontObject
    if font then return font end
end

function mt:SetFontString(fs)
    -- 0x009777c0: anything but a font string object is the usage line.
    if type(fs) ~= 'table' then __WoweeUsageError(self, 'Usage: %s:SetFontString(fontstring)') end
    if fs == self.__fontString then return end
    self.__fontString = fs
    if not fs then return end
    local font = self.__normalFontObject
    if fs.GetNumPoints and fs.SetPoint and fs:GetNumPoints() == 0 then
        local point = labelPoint(font)
        fs:SetPoint(point, self, point)
    end
    __WoweeButtonFont(self)
end

function mt:GetFontString()
    return self.__fontString
end

function __WoweeButtonLabel(self)
    if not self.__fontString and self.CreateFontString then
        self:SetFontString(self:CreateFontString(nil, 'OVERLAY'))
    end
    return self.__fontString
end
)LUA";

} // namespace wowee::addons
