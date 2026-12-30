#pragma once

/**
 * addon_lua_snippets.hpp - the Lua this client injects into the interface.
 *
 * Two of these are long enough to hide a mistake in: the options panels, which
 * build twelve categories of control out of the settings schema, and the coin
 * clearance, which reaches into MoneyFrame_Update. They lived as raw string
 * literals inside the functions that ran them, where a syntax error is not a
 * build failure - executeString simply answers false and the client carries on
 * with a warning in a log that is warning-only.
 *
 * Out here they can be handed to Lua by a test, which is the only way a
 * mistake in them is found before a player finds it.
 */

namespace wowee {
namespace addons {

/// The channel notices GlobalStrings has no format for
/// (chat_channels::noticeFallbackFormat), in the client's language.
///
/// Run once the client's locale is known - LuaEngine::setLuaServices, which is
/// what hands GetLocale the expansion profile. It ran in the bootstrap before,
/// when GetLocale had no profile to read and answered enUS: a German client
/// was told in English. Run again it puts the language right: what it set
/// before is its own and is replaced, and a GlobalStrings that has the string
/// keeps it.
inline constexpr const char* kNoticeFallbackLua = R"LUA(
if CHAT_NOT_IN_LFG_NOTICE == nil or CHAT_NOT_IN_LFG_NOTICE == __WoweeNoticeFallbackSet then
    CHAT_NOT_IN_LFG_NOTICE = __WoweeNoticeFallback('NOT_IN_LFG', GetLocale and GetLocale() or 'enUS')
    __WoweeNoticeFallbackSet = CHAT_NOT_IN_LFG_NOTICE
end
)LUA";

/// The client's own settings, as panels in FrameXML's Interface Options.
///
/// Built from WoweeSettingList() rather than written out, so a setting added to
/// the schema appears without anyone editing Lua.
inline constexpr const char* kWoweeOptionsPanelLua = R"LUA(
local list = WoweeSettingList and WoweeSettingList()
if not list or #list == 0 then return end

local ROOT = "WoWee"

-- The panels' own words in the client's language: German for a German
-- client, as the rows themselves are (WoweeSettingList gives each its label,
-- tooltip and choices that way); English otherwise.
local GERMAN = GetLocale and GetLocale() == "deDE"
local function say(en, de)
    if GERMAN then return de end
    return en
end

-- The panel container is 413 wide and 428 tall - measured off the real
-- FrameXML rather than assumed, after "623 by a little under 500" had been
-- written here long enough to be quoted into three other places. Two columns
-- of about 180 fit side by side with room for a slider's own labels. A
-- category that outgrows both columns is a category that wants splitting;
-- rather than clip it, the layout keeps going down the second column and the
-- overflow is visible, which is the version of this failure someone notices.
-- Which of the three options frames each category belongs on. The game menu
-- has a button for each, and a setting the player cannot reach from one of
-- them may as well not exist.
-- Every setting by key, so a greyed control can name the one it waits on by
-- its label rather than by its schema key.
local byKey = {}
for _, s in ipairs(list) do byKey[s.key] = s end

local kCategoryHost = {
    ["Graphics"]     = "video",
    ["Shadows"]      = "video",
    ["Detail"]       = "video",
    ["Grass"]        = "video",
    ["Water"]        = "video",
    ["Ray Tracing"]  = "video",
    ["Upscaling"]    = "video",
    ["Display"]      = "video",
    -- The lighting's parts, by hand: graphics settings like the rest, so on
    -- the Video frame, and last - after Display - since they are for looking
    -- at the picture rather than for choosing it (kLastOnVideo).
    ["Debug Graphics"] = "video",
    ["Debug Time"]     = "video",
    ["Debug Lights"]   = "video",
    ["Debug Glow"]     = "video",
    ["Debug Shadows"]  = "video",
    ["Sound"]        = "audio",
    ["Sound Effects"] = "audio",
}

-- Where a panel's controls start. The rest of the column arithmetic - how
-- many there are, how wide, and where the bottom is - is measured off the
-- panel in newLayout, because the three frames that host these panels are not
-- the same width. There were constants for those too, describing a container
-- 623 wide that nothing is laid out in; they were left behind when the
-- builder started measuring, and the layout test went on checking them.
local COLUMN_TOP    = -52

-- Frame names are looked up in _G, so a category's name has to survive being
-- part of one. "Combat & HUD" would not.
local function slug(text)
    return (tostring(text):gsub("[^%a%d]", ""))
end

-- A number as a person reads it: no trailing zeros, and no lone point.
local function num(v)
    if v == math.floor(v) then return tostring(math.floor(v)) end
    return (string.format("%.2f", v):gsub("0+$", ""):gsub("%.$", ""))
end

-- Whether two setting values are the same one. Numbers by value, loosely: the
-- schema's defaults arrive as single-precision floats, 0.4 as
-- 0.40000000596046, while a setting reads back as the text "0.4".
local function sameValue(a, b)
    local x, y = tonumber(a), tonumber(b)
    if x and y then return math.abs(x - y) <= 1e-5 * math.max(1, math.abs(y)) end
    return tostring(a) == tostring(b)
end

-- Whether a control is worth offering yet, from the schema's own test against
-- another setting: "" always, "key" whenever that one is on, "key=2" and
-- "key!=2" comparing its value.
--
-- The same rule the settings window applies, because it is the same field.
-- Without it these panels offered the FSR quality dropdown with upscaling off
-- and the anti-aliasing dropdown while FSR 3 was doing its own - controls that
-- answer, save, and change nothing.
-- What a greyed control is waiting for, in words.
--
-- The schema states the condition as "shadows" or "upscaling!=2", which says
-- nothing to a player looking at a slider that will not move. Reported as
-- "drop downs are greyed out" with no idea which of them were deliberate.
-- Whether the ray traced lighting runs: asked for, and the device runs it.
local function rayTracingOn()
    local rt = byKey["raytracedlighting"]
    if not rt or (rt.unavailable and rt.unavailable ~= "") then return false end
    local mode = WoweeGetSetting("raytracedlighting")
    return mode ~= nil and mode ~= "" and mode ~= "0"
end

-- One clause of enabledwhen ("key", "key=v", "key!=v") in words.
local function clauseInWords(test)
    local key, want = test:match("^(.-)!=(.*)$")
    local negated = key ~= nil
    if not key then key, want = test:match("^(.-)=(.*)$") end
    if not key then key = test end
    local other = byKey[key]
    local name = other and other.label or key
    if want == nil then
        return say("Available when " .. name .. " is on.", "Verfügbar, wenn " .. name .. " an ist.")
    end
    -- The value by its own label where the schema names one, so the line reads
    -- "when Upscaling is not FSR 2" rather than "is not 2".
    local choice = want
    if other and other.choices and other.choices ~= "" then
        local i = 0
        for piece in (other.choices .. "|"):gmatch("([^|]*)|") do
            if tostring(i) == want then choice = piece break end
            i = i + 1
        end
    end
    if negated then
        return say("Available when " .. name .. " is not " .. choice .. ".",
                   "Verfügbar, außer bei " .. name .. ": " .. choice .. ".")
    end
    return say("Available when " .. name .. " is " .. choice .. ".",
               "Verfügbar bei " .. name .. ": " .. choice .. ".")
end

local function waitingOn(setting)
    -- What this device lacks for it comes first: no other setting changes that.
    if setting.unavailable and setting.unavailable ~= "" then return setting.unavailable end
    -- What the traced lighting makes moot, greyed only while it is on.
    if setting.rtignored and setting.rtignored ~= "" then return setting.rtignored end
    local test = setting.enabledwhen
    if not test or test == "" then return nil end
    -- Clauses joined by '&', each its own line.
    local lines = {}
    for clause in (test .. "&"):gmatch("([^&]*)&") do
        if clause ~= "" then table.insert(lines, clauseInWords(clause)) end
    end
    return table.concat(lines, "\n")
end

local function clauseHolds(test)
    if not test or test == "" then return true end
    local key, want = test:match("^(.-)!=(.*)$")
    if key then return WoweeGetSetting(key) ~= want end
    key, want = test:match("^(.-)=(.*)$")
    if key then return WoweeGetSetting(key) == want end
    local value = WoweeGetSetting(test)
    return value ~= nil and value ~= "" and value ~= "0"
end

local function isEnabled(setting)
    if setting.unavailable and setting.unavailable ~= "" then return false end
    if setting.rtignored and setting.rtignored ~= "" and rayTracingOn() then return false end
    local test = setting.enabledwhen
    if not test or test == "" then return true end
    for clause in (test .. "&"):gmatch("([^&]*)&") do
        if not clauseHolds(clause) then return false end
    end
    return true
end

-- Greyed rather than hidden, so the panel keeps its shape and a player can see
-- both that the setting exists and what it is waiting on.
local function setEnabled(widget, label, enabled)
    if widget.Enable and widget.Disable then
        if enabled then widget:Enable() else widget:Disable() end
    end
    if not label then return end
    -- The colour a label goes back to is the one it was created with, read
    -- once: a checkbox's is white and a slider's is the gold heading colour,
    -- and picking either would be wrong for the other half of the panel.
    if not label.woweeColor then
        local r, g, b = 1, 1, 1
        if label.GetTextColor then r, g, b = label:GetTextColor() end
        label.woweeColor = {r or 1, g or 1, b or 1}
    end
    if enabled then
        label:SetTextColor(label.woweeColor[1], label.woweeColor[2], label.woweeColor[3])
    else
        label:SetTextColor(0.5, 0.5, 0.5)
    end
end

-- The tooltip with the reason under it, when there is one.
local function joinReason(tip, reason)
    if not reason then return tip end
    if not tip or tip == "" then return reason end
    return tip .. "\n" .. reason
end

-- The game's own hover text, one line per line of the schema's tooltip.
local function withTooltip(widget, title, tip)
    if not tip or tip == "" then return end
    widget:SetScript("OnEnter", function(self)
        GameTooltip:SetOwner(self, "ANCHOR_RIGHT")
        GameTooltip:SetText(title, 1, 1, 1)
        for line in tostring(tip):gmatch("[^\n]+") do
            GameTooltip:AddLine(line, nil, nil, nil, true)
        end
        GameTooltip:Show()
    end)
    widget:SetScript("OnLeave", function() GameTooltip:Hide() end)
end

-- Where the next control goes, and when to start the second column.
--
-- Measured from the panel rather than taken from COLUMN_X, because the three
-- frames that host these panels do not have containers of one width. The
-- Interface frame's is the 623 those constants describe; the Video frame's is
-- around four hundred, because a category list the same size sits inside a
-- narrower frame. Laid out at 326 regardless, the second column started past
-- the right edge and every control in it hung off the side of the panel.
--
-- Two columns only when both fit with a gap. Otherwise one, down the middle of
-- whatever there is: a column running off the edge is worse than a long one.
local function newLayout(panel)
    -- Both dimensions from the panel, because neither constant was right.
    --
    -- COLUMN_X put the second column at 326 with a width of 290, which needs a
    -- container 623 wide; the real one is 413, on the Interface frame as much
    -- as the Video one, so everything in column two hung off the right edge.
    -- Falling back to a single column then moved the overflow to the bottom:
    -- eleven graphics controls need more height than one column has, and
    -- COLUMN_BOTTOM at -436 was already past a panel 428 tall, so nothing
    -- wrapped and the tail ran off the page.
    --
    -- So: as many columns as fit at a width still worth having, and a bottom
    -- that is the panel's own.
    local width = panel:GetWidth() or 0
    local height = panel:GetHeight() or 0
    if width <= 0 then width = 413 end
    if height <= 0 then height = 428 end

    local margin, gap, minWidth = 12, 14, 170
    local columns, columnWidth = {}, 0
    local twoWide = (width - margin * 2 - gap) / 2
    if twoWide >= minWidth then
        columnWidth = math.floor(twoWide)
        columns = {margin, margin + columnWidth + gap}
    else
        columnWidth = math.max(minWidth, width - margin * 2)
        columns = {margin}
    end

    return {panel = panel, column = 1, y = COLUMN_TOP,
            columns = columns, columnWidth = columnWidth,
            bottom = -(height - 10)}
end

-- `keepWith` is room that must fit after this in the same column - a heading's
-- first control - or both go to the next one.
local function reserve(layout, height, keepWith)
    local needed = height + (keepWith or 0)
    if layout.y - needed < layout.bottom and layout.column < #layout.columns then
        layout.column = layout.column + 1
        layout.y = COLUMN_TOP
    end
    local x, y = layout.columns[layout.column], layout.y
    layout.y = layout.y - height
    return x, y
end

-- Kept with its first control. A heading that only just fitted at the foot of
-- a column stayed there while the control under it went to the top of the
-- next, so "Effects" sat alone at the bottom of the Detail page's first column
-- with nothing beneath it and its three settings across the page.
local function addHeading(layout, text, firstControlHeight)
    local x, y = reserve(layout, 32, firstControlHeight)
    local label = layout.panel:CreateFontString(nil, "ARTWORK", "GameFontNormal")
    label:SetPoint("TOPLEFT", x, y - 4)
    label:SetText(text)
    local rule = layout.panel:CreateTexture(nil, "ARTWORK")
    rule:SetTexture("Interface\\Buttons\\WHITE8X8")
    rule:SetVertexColor(0.5, 0.42, 0.22, 0.7)
    rule:SetWidth(layout.columnWidth)
    rule:SetHeight(1)
    rule:SetPoint("TOPLEFT", x, y - 22)
end

-- A region the control's template was expected to declare, or nothing.
--
-- These controls inherit WotLK's option templates, which declare $parentText
-- and, on a slider, $parentLow and $parentHigh. A 1.12 interface loads no
-- OptionsPanelTemplates.xml at all, so CreateFrame finds no template, applies
-- nothing, and none of those names is ever created.
--
-- rawget, so every key answers the same way. Through _G the answer depends on
-- whether the name happens to contain a digit: the missing-global fallback
-- hands back a silent no-op for most of them and a plain nil for those, since
-- a digit means an instance rather than an API name. So sixteen of these
-- labels were quietly set on a stand-in and never appeared, while showbar2 -
-- one setting, named for the bar it shows - raised instead, and raising here
-- happens inside buildPanel, which lost the client's whole options category.
local function templateRegion(name, suffix)
    return rawget(_G, name .. suffix)
end

-- A label of our own, for where the template gave none. Anchored to the
-- control rather than to the column so it lands where the template's would
-- have, and created on the panel so it is torn down with everything else.
local function ownLabel(panel, control, font, point, relPoint, ox, oy)
    local label = panel:CreateFontString(nil, "ARTWORK", font)
    label:SetPoint(point, control, relPoint, ox, oy)
    return label
end

-- The three controls. Each answers a read function and a write function, so
-- one refresh walks all of them without caring which kind it is holding.

-- A label wider than the room it has takes the smaller font, so that it stays
-- in its column rather than running under the next one. Measured once, with
-- the widest text it will hold, before anything reads its colour.
local function fitLabel(fontString, text, width)
    if not fontString or not fontString.GetStringWidth or not fontString.SetFontObject then return end
    local shown = fontString:GetText()
    fontString:SetText(text)
    if (fontString:GetStringWidth() or 0) > width and GameFontHighlightSmall then
        fontString:SetFontObject(GameFontHighlightSmall)
    end
    fontString:SetText(shown)
end

local function addCheckButton(layout, panel, setting, onChanged)
    local x, y = reserve(layout, 27)
    local name = panel:GetName() .. setting.key
    local button = CreateFrame("CheckButton", name, panel,
                               "InterfaceOptionsCheckButtonTemplate")
    button:SetPoint("TOPLEFT", x, y)
    local label = templateRegion(name, "Text")
                  or ownLabel(panel, button, "GameFontHighlight", "LEFT", "RIGHT", 2, 1)
    label:SetText(setting.label)
    fitLabel(label, setting.label, layout.columnWidth - 30)
    button:SetScript("OnClick", function(self)
        WoweeSetSetting(setting.key, self:GetChecked() and "1" or "0")
        -- Ticking one of these can be what makes another control live -
        -- normal mapping gates its strength, each extra bar gates its offsets
        -- - so the rest of the panel is re-read. A click is one event, unlike
        -- a slider drag, so there is nothing to throttle here.
        if onChanged then onChanged(setting.key) end
    end)
    withTooltip(button, setting.label,
                joinReason(setting.tooltip, waitingOn(setting)))
    return {
        read = function()
            button:SetChecked(WoweeGetSetting(setting.key) == "1")
            setEnabled(button, label, isEnabled(setting))
        end,
        write = function(value) WoweeSetSetting(setting.key, value) end,
    }
end

local function addSlider(layout, panel, setting)
    local x, y = reserve(layout, 50)
    local name = panel:GetName() .. setting.key
    local slider = CreateFrame("Slider", name, panel, "OptionsSliderTemplate")
    slider:SetPoint("TOPLEFT", x + 4, y - 14)
    slider:SetWidth(layout.columnWidth - 20)
    slider:SetMinMaxValues(setting.min, setting.max)
    slider:SetValueStep(setting.step)
    local low = templateRegion(name, "Low")
                or ownLabel(panel, slider, "GameFontHighlightSmall",
                            "TOPLEFT", "BOTTOMLEFT", 0, 2)
    local high = templateRegion(name, "High")
                 or ownLabel(panel, slider, "GameFontHighlightSmall",
                             "TOPRIGHT", "BOTTOMRIGHT", 0, 2)
    low:SetText(num(setting.min))
    high:SetText(num(setting.max))
    local valueText = templateRegion(name, "Text")
                      or ownLabel(panel, slider, "GameFontHighlight",
                                  "BOTTOMLEFT", "TOPLEFT", 0, 2)

    -- The value belongs beside the name rather than under the thumb: the
    -- template has nowhere to put a moving label, and a slider whose number is
    -- only in a tooltip is a slider nobody can set to a particular value.
    local function showValue(value)
        valueText:SetText(setting.label .. ":  " .. num(value))
    end
    fitLabel(valueText, setting.label .. ":  " .. num(setting.max), layout.columnWidth)
    -- Only a drag writes. read() moves the thumb to the setting, and SetValue
    -- fires this; writing from it put every slider on the page back each time
    -- the window opened - applied again, saved again, and as the float the
    -- thumb holds, so a fog strength of 0.4 went back as 0.40000000596046.
    local reading = false
    slider:SetScript("OnValueChanged", function(self, value)
        showValue(value)
        if not reading then WoweeSetSetting(setting.key, tostring(value)) end
    end)
    withTooltip(slider, setting.label,
                joinReason(setting.tooltip, waitingOn(setting)))
    return {
        read = function()
            local value = tonumber(WoweeGetSetting(setting.key)) or setting.min
            reading = true
            slider:SetValue(value)
            reading = false
            showValue(value)
            local enabled = isEnabled(setting)
            setEnabled(slider, valueText, enabled)
            -- Its range greys with it, as BlizzardOptionsPanel_Slider_Disable
            -- greys the template's Low and High.
            setEnabled(low, low, enabled)
            setEnabled(high, high, enabled)
        end,
        write = function(value) WoweeSetSetting(setting.key, value) end,
    }
end

local function addDropdown(layout, panel, setting, onChanged)
    local x, y = reserve(layout, 50)
    local name = panel:GetName() .. setting.key

    local label = panel:CreateFontString(nil, "ARTWORK", "GameFontHighlightSmall")
    label:SetPoint("TOPLEFT", x + 2, y - 2)
    label:SetText(setting.label)

    local choices = {}
    for choice in tostring(setting.choices or ""):gmatch("[^|]+") do
        table.insert(choices, choice)
    end
    -- The order they are shown in, as stored indices from 0, where it is not
    -- the stored order (the quality preset): shown[n] is the n-th entry's
    -- index into choices, from 1.
    local shown = {}
    for stored in tostring(setting.order or ""):gmatch("[^|]+") do
        table.insert(shown, (tonumber(stored) or 0) + 1)
    end
    if #shown ~= #choices then
        shown = {}
        for index = 1, #choices do shown[index] = index end
    end

    -- The dropdown template carries about sixteen units of its own inset on the
    -- left, so it is anchored back by that much to line its box up with the
    -- checkboxes above it.
    local dropdown = CreateFrame("Frame", name, panel, "UIDropDownMenuTemplate")
    dropdown:SetPoint("TOPLEFT", x - 14, y - 16)
    -- UIDropDownMenu_SetWidth swapped its arguments at 2.0: 1.12 takes
    -- (width, frame) and everything after takes (frame, width). Called the
    -- later way on a 1.12 interface, the frame arrives as a width and the
    -- number as the frame - and uidropdownmenu.lua then indexes the number,
    -- which raised there and lost this panel with it.
    if (__WoweeInterfaceVersion or 0) >= 20000 then
        UIDropDownMenu_SetWidth(dropdown, layout.columnWidth - 60)
    else
        UIDropDownMenu_SetWidth(layout.columnWidth - 60, dropdown)
    end

    local function selected()
        return math.floor(tonumber(WoweeGetSetting(setting.key)) or 0) + 1
    end
    UIDropDownMenu_Initialize(dropdown, function(self, level)
        for _, index in ipairs(shown) do
            local choice = choices[index]
            local info = UIDropDownMenu_CreateInfo()
            info.text = choice
            info.value = index
            info.checked = (index == selected())
            -- A choice this device cannot run, greyed with why
            -- (choiceunavailable, keyed by the stored index from 0).
            local why = setting.choiceunavailable and setting.choiceunavailable[index - 1]
            if why and why ~= "" then
                info.disabled = 1
                info.text = choice .. " - " .. why
            end
            info.func = function(button)
                WoweeSetSetting(setting.key, tostring(button.value - 1))
                UIDropDownMenu_SetText(dropdown, choices[button.value])
                CloseDropDownMenus()
                -- A dropdown can change other settings - the quality preset
                -- sets nine of them - so the rest of the panel is re-read.
                -- Only dropdowns do this: a slider would do it on every frame
                -- of a drag.
                if onChanged then onChanged(setting.key) end
            end
            UIDropDownMenu_AddButton(info, level)
        end
    end)
    withTooltip(dropdown, setting.label,
                joinReason(setting.tooltip, waitingOn(setting)))
    return {
        read = function()
            UIDropDownMenu_SetText(dropdown, choices[selected()] or "")
            local enabled = isEnabled(setting)
            setEnabled(dropdown, label, enabled)
            -- A dropdown is a frame rather than a button, so it has no Enable
            -- of its own; this is what the interface's own panels call.
            if enabled then
                if UIDropDownMenu_EnableDropDown then UIDropDownMenu_EnableDropDown(dropdown) end
            else
                if UIDropDownMenu_DisableDropDown then UIDropDownMenu_DisableDropDown(dropdown) end
            end
        end,
        write = function(value) WoweeSetSetting(setting.key, value) end,
    }
end

-- One panel per category, in the order the schema first mentions each.
local order, byCategory = {}, {}
for _, setting in ipairs(list) do
    if not byCategory[setting.category] then
        byCategory[setting.category] = {}
        table.insert(order, setting.category)
    end
    table.insert(byCategory[setting.category], setting)
end
-- The Debug pages after every other one on the Video frame, in their own
-- order. The schema lists them beside the graphics rows they tune, which put
-- them between Detail and Upscaling in the frame's list.
local kLastOnVideo = {
    "Debug Graphics", "Debug Time", "Debug Lights", "Debug Glow", "Debug Shadows",
}
do
    local isLast = {}
    for _, name in ipairs(kLastOnVideo) do isLast[name] = true end
    local kept = {}
    for _, name in ipairs(order) do
        if not isLast[name] then table.insert(kept, name) end
    end
    for _, name in ipairs(kLastOnVideo) do
        if byCategory[name] then table.insert(kept, name) end
    end
    order = kept
end

-- Every panel registered, and every heading they nest under, so both can be
-- opened once the whole list exists.
local registered = {}
local headings = {}

-- The frame a category's panel belongs to, and the container inside it.
--
-- Needed before the controls are laid out, not just before registration: the
-- layout measures the container to decide how many columns fit, and an
-- unparented panel has no width to measure.
local function hostContainerFor(category)
    local host = kCategoryHost[category]
    local frame
    if host == "video" then frame = VideoOptionsFrame
    elseif host == "audio" then frame = AudioOptionsFrame
    else frame = InterfaceOptionsFrame end
    -- .panelContainer, or the global the XML names it by. VideoOptionsFrame
    -- and AudioOptionsFrame set the field; InterfaceOptionsFrame does not, and
    -- only has InterfaceOptionsFramePanelContainer - so its panels were left
    -- unparented, sized zero, and laid out against nothing.
    local container = frame and frame.panelContainer
    if not container and frame and frame.GetName then
        container = _G[(frame:GetName() or "") .. "PanelContainer"]
    end
    return frame, container
end

-- Every control on every page, so a change that sets other settings - the
-- quality preset sets rows on Details and the Debug pages, volumetric light
-- makes the Debug: Glow rows live - is shown on all of them at once, as the
-- 3.3.5a client's video page sets every control when a level is chosen
-- (VideoOptionsEffectsPanel_SetVideoQuality). Re-read on its own page only,
-- the other pages kept the old values until the window was opened again.
local everyControl = {}

-- What every page held when each options window was last opened, by window.
-- A quality preset chosen on the Video window also sets rows on pages another
-- window hosts - the field of view on the Camera page - which that window's
-- pages had not seen, so the Video window's Cancel left the field of view as
-- the preset had put it while everything else came back.
local openedByWindow = {}
local function snapshotWindow(frame)
    local held = {}
    for _, control in ipairs(everyControl) do held[control.key] = WoweeGetSetting(control.key) end
    openedByWindow[frame] = held
end
-- Put back every page's settings that differ from what the window was opened
-- with: the quality preset first, which sets many of them, then the rest as
-- they were. Only what differs is written (see panel.cancel).
local function restoreWindow(frame)
    local held = frame and openedByWindow[frame]
    if not held then return end
    local function putBack(control)
        local was = held[control.key]
        if was and not sameValue(WoweeGetSetting(control.key), was) then control.write(was) end
    end
    for _, control in ipairs(everyControl) do
        if control.key == "graphicspreset" then putBack(control) end
    end
    for _, control in ipairs(everyControl) do
        if control.key ~= "graphicspreset" then putBack(control) end
    end
    for _, control in ipairs(everyControl) do control.read() end
end

local function buildPanel(category, settings)
    local panel = CreateFrame("Frame", "WoweeOptions" .. slug(category))
    -- Parented and sized before anything is laid out inside it. See
    -- hostContainerFor and newLayout.
    local hostFrame, container = hostContainerFor(category)
    if container then
        panel:SetParent(container)
        panel:ClearAllPoints()
        panel:SetAllPoints(container)
        panel:Hide()
    end
    -- The name the lists show, in the client's language. The frame's own
    -- name above keeps the schema's, which stays the same in every locale.
    local shown = settings[1] and settings[1].categorylabel or category
    if not shown or shown == "" then shown = category end
    panel.name = shown
    panel.parent = ROOT

    local title = panel:CreateFontString(nil, "ARTWORK", "GameFontNormalLarge")
    title:SetPoint("TOPLEFT", 16, -16)
    title:SetText(ROOT .. ": " .. shown)

    local layout = newLayout(panel)
    local controls = {}
    local heading = nil
    -- Declared before the controls because a dropdown's handler calls it, and
    -- the controls are what it walks.
    -- Every page's, not this one's alone (everyControl): only what they
    -- show, so Cancel still puts back what each page had when it was opened.
    local function rereadOthers(changedKey)
        for _, control in ipairs(everyControl) do
            if control.key ~= changedKey then control.read() end
        end
    end
    for _, setting in ipairs(settings) do
        if setting.section ~= "" and setting.section ~= heading then
            heading = setting.section
            local headingText = setting.sectionlabel
            if not headingText or headingText == "" then headingText = heading end
            addHeading(layout, headingText, setting.kind == "bool" and 27 or 50)
        end
        local control
        if setting.kind == "bool" then
            control = addCheckButton(layout, panel, setting, rereadOthers)
        elseif setting.kind == "enum" then
            control = addDropdown(layout, panel, setting, rereadOthers)
        else
            control = addSlider(layout, panel, setting)
        end
        control.key = setting.key
        table.insert(controls, control)
        table.insert(everyControl, control)
    end

    -- Everything applies as it is changed, so Okay has nothing left to do.
    -- Cancel does: it puts back what was there when the panel was last shown,
    -- which is what the button promises and what the old version of this panel
    -- quietly did not honour.
    local opened = {}
    panel.refresh = function()
        for _, control in ipairs(controls) do
            opened[control.key] = WoweeGetSetting(control.key)
            control.read()
        end
    end
    panel.okay = function()
        for _, control in ipairs(controls) do
            opened[control.key] = WoweeGetSetting(control.key)
        end
        -- Kept as it is now: Apply leaves the window open, and its Cancel
        -- goes back to here.
        if hostFrame and openedByWindow[hostFrame] then snapshotWindow(hostFrame) end
    end
    -- Both put back only what differs. Writing a setting applies it, and
    -- Cancel with nothing changed wrote every row on every page: full screen
    -- chose the display mode again, vertical sync rebuilt the swapchain,
    -- anti-aliasing its pipelines.
    panel.cancel = function()
        -- Every page as the window was opened with, the other windows' pages
        -- among them; the window's other panels then find nothing to do.
        restoreWindow(hostFrame)
        for _, control in ipairs(controls) do
            local was = opened[control.key]
            if was and not sameValue(WoweeGetSetting(control.key), was) then
                control.write(was)
            end
        end
        panel.refresh()
    end
    -- The game puts a Defaults button on every options panel, and this was a
    -- function that did nothing - the schema had no defaults to put back. It
    -- has now, so the button does what it says for this panel's settings and
    -- leaves every other panel's alone.
    panel.default = function()
        for _, setting in ipairs(settings) do
            if not sameValue(WoweeGetSetting(setting.key), setting.default) then
                WoweeSetSetting(setting.key, tostring(setting.default))
            end
        end
        panel.refresh()
        -- The quality preset among them sets other pages' rows too.
        rereadOthers(nil)
    end

    -- Where a player will actually look for it.
    --
    -- These were all registered into Interface Options' AddOns tab, which is
    -- two levels down from the game menu and is where an addon's settings go -
    -- not the client's own. Reported as the options still being missing, and
    -- fairly: pressing Video showed the game's video panel and nothing of ours.
    --
    -- So each category goes to the frame its own button opens. The graphics
    -- ones join Video, the sound ones join Sound, and the rest join the
    -- Interface list beside the game's own categories.
    -- The panel has to be a child of the frame's panel container before it is
    -- registered. OptionsList_DisplayPanel positions it with
    --
    --     local panelContainer = panel:GetParent()
    --     panel:SetPoint("TOPLEFT", panelContainer, "TOPLEFT")
    --
    -- so the parent is what decides where it lands, and AddCategory does not
    -- set one - Blizzard's own panels are declared in XML as children of
    -- $parentPanelContainer and arrive parented. Ours were created with no
    -- parent at all, so every control drew from the screen's top-left corner,
    -- over the player frame and the chat log, while the panel it belonged to
    -- stayed empty.
    -- The panel was parented and sized in buildPanel, which the layout needs.
    local host = kCategoryHost[category]
    if host == "video" and VideoOptionsFrame and OptionsFrame_AddCategory then
        OptionsFrame_AddCategory(VideoOptionsFrame, panel)
    elseif host == "audio" and AudioOptionsFrame and OptionsFrame_AddCategory then
        OptionsFrame_AddCategory(AudioOptionsFrame, panel)
    else
        InterfaceOptions_AddCategory(panel)
    end
    table.insert(registered, panel)
end

-- A heading of our own on each frame that hosts one of our categories.
--
-- Both AddCategory functions nest a panel under an existing one whose name
-- matches panel.parent, so a heading registered first collects everything
-- after it. Without one our Sound category sat directly beside the game's own
-- Sound and the list read as two of the same thing.
local headingCount = 0
local function addHostHeading(hostFrame, blurbText)
    -- Named after the frame it goes on, not after tostring() of it.
    --
    -- That put the table's address in the global name -
    -- "WoweeOptionsHeadingtable: 0x609bda79b110" - so the name was different
    -- every run, could not be typed or looked up, and is not a shape a frame
    -- name is allowed to take. Nothing referenced it, which is why it went
    -- unnoticed rather than why it was fine.
    headingCount = headingCount + 1
    local hostName = hostFrame and hostFrame.GetName and hostFrame:GetName()
    if not hostName or hostName == "" then hostName = "Host" .. headingCount end
    local heading = CreateFrame("Frame", "WoweeOptionsHeading" .. hostName)
    -- Parented and sized like any other panel. Left unparented it anchored to
    -- the screen, so this heading's title and blurb were drawn over the player
    -- frame in the top-left corner rather than inside the options frame - the
    -- same fault the category panels had, in the one place that did not get
    -- the fix.
    local container = hostFrame and hostFrame.panelContainer
    if container then
        heading:SetParent(container)
        heading:ClearAllPoints()
        heading:SetAllPoints(container)
        heading:Hide()
    end
    heading.name = ROOT
    local title = heading:CreateFontString(nil, "ARTWORK", "GameFontNormalLarge")
    title:SetPoint("TOPLEFT", 16, -16)
    title:SetText(ROOT)
    local blurb = heading:CreateFontString(nil, "ARTWORK", "GameFontHighlight")
    blurb:SetPoint("TOPLEFT", 16, -48)
    -- Inside the panel rather than 560 wide, which is wider than the 413 the
    -- container actually is.
    blurb:SetWidth(math.max(200, (container and container:GetWidth() or 413) - 32))
    blurb:SetJustifyH("LEFT")
    blurb:SetJustifyV("TOP")
    blurb:SetText(blurbText)
    heading.okay = function() end
    heading.cancel = function() end
    heading.default = function() end
    heading.refresh = function() end
    if hostFrame and OptionsFrame_AddCategory then
        OptionsFrame_AddCategory(hostFrame, heading)
    end
    table.insert(headings, heading)
    return heading
end

-- The root. It holds no controls of its own: what it is for is to say what
-- this client's own settings are, and where the six that are not here live.
--
-- The "needs N" notes below are measured rather than estimated: every block
-- was laid out at the width this panel really has, and its GetStringHeight
-- read back through the headless runner. They were guesses before, and three
-- of them were short - the About block said it needed 42 where four lines of
-- that font are 58 - which is how the client's name and the author's line
-- ended up drawn over the Okay and Cancel buttons.
--
-- The page is full: it ends at 427 of the 428 the container has. A block that
-- grows takes the room from another one rather than from the bottom, and the
-- layout test says so the moment it does not.
-- The root panel is laid out by hand rather than generated, so the anchors
-- below carry the room each block needs as a "needs N" note. A test reads
-- those and checks nothing is placed inside anything else - which is how a
-- search box came to be drawn straight through the two blocks under it, with
-- every behavioural check still passing.
local root = CreateFrame("Frame", "WoweeOptionsRoot")
root.name = ROOT

-- The room this panel actually has.
--
-- Every width below was 560, which is not a number from anywhere: the frame
-- the game puts these panels in is 648 wide and the container inside it 413,
-- so a 560-wide rule ran a third of its length outside the window and the
-- text beside it wrapped against nothing. Read off the container instead,
-- with the measured figure as the fallback for a run where it has not loaded.
local rootContainer = rawget(_G, "InterfaceOptionsFramePanelContainer")
local CONTENT_WIDTH = math.max(200, (rootContainer and rootContainer:GetWidth() or 413) - 32)

local rootTitle = root:CreateFontString(nil, "ARTWORK", "GameFontNormalLarge")
rootTitle:SetPoint("TOPLEFT", 16, -16) -- needs 22
rootTitle:SetText(ROOT)

local blurb = root:CreateFontString(nil, "ARTWORK", "GameFontHighlight")
blurb:SetPoint("TOPLEFT", 16, -42) -- needs 44
blurb:SetWidth(CONTENT_WIDTH)
blurb:SetJustifyH("LEFT")
blurb:SetJustifyV("TOP")
blurb:SetText(say("This client's own settings, under the headings below. "
    .. "Everything takes effect as you change it; Cancel puts back what was "
    .. "there when you opened the panel.",
    "Die eigenen Einstellungen dieses Clients, unter den Überschriften unten. "
    .. "Alles wirkt sofort; Abbrechen stellt wieder her, was beim Öffnen "
    .. "eingestellt war."))

local elsewhere = root:CreateFontString(nil, "ARTWORK", "GameFontNormalSmall")
elsewhere:SetPoint("TOPLEFT", 16, -235) -- needs 15
elsewhere:SetText(say("In the game's own panels", "In den Fenstern des Spiels"))

local elsewhereRule = root:CreateTexture(nil, "ARTWORK")
elsewhereRule:SetTexture("Interface\\Buttons\\WHITE8X8")
elsewhereRule:SetVertexColor(0.5, 0.42, 0.22, 0.7)
elsewhereRule:SetWidth(CONTENT_WIDTH)
elsewhereRule:SetHeight(1)
elsewhereRule:SetPoint("TOPLEFT", 16, -253) -- needs 2

local elsewhereText = root:CreateFontString(nil, "ARTWORK", "GameFontHighlightSmall")
elsewhereText:SetPoint("TOPLEFT", 16, -263) -- needs 72
elsewhereText:SetWidth(CONTENT_WIDTH)
elsewhereText:SetJustifyH("LEFT")
elsewhereText:SetJustifyV("TOP")
-- As data rather than only as a sentence, because the search box above reads
-- it too. Typing "view distance" used to answer "No setting matches that" on a
-- panel that says two inches lower where view distance is.
--
-- Music and ambience were on this list and should not have been: they are rows
-- in the schema, drawn on our own Sound panel. The game's controls for them
-- reach the same values through getAudioSetting, which is what stops the two
-- disagreeing - not their being left out of here.
WOWEE_SETTINGS_ELSEWHERE = {
    -- "gamma (brightness)" because it is one control with two names: the
    -- game's panel calls it gamma, this client's own window calls it
    -- brightness, and SetGamma is what both of them end up in. A player who
    -- knows it by either word finds it.
    -- View distance, ground clutter and gamma were named here and are not
    -- any more: they are rows on this client's own Graphics, Detail and
    -- Display pages, along with everything else the retired Effects panel
    -- used to carry. What is left of the game's Video options is the
    -- window itself.
    { panel = say("Video", "Grafik"),
      names = { say("resolution", "Auflösung"), say("interface scale", "UI-Skalierung") } },
    -- Sound had a row here and does not any more: the master volume, the mute
    -- and the effects scale are on this client's own Sound and Sound Effects
    -- pages, with the switches that used to sit beside them. Interface is
    -- gone the same way - mouse sensitivity, the minimap clock and friendly
    -- nameplates are rows on Camera, Minimap and Combat & HUD.
    { panel = say("Key Bindings", "Tastaturbelegung"), names = { say("every key", "jede Taste") } },
}

-- No blank line after the sentence. The panel is 428 tall and the content
-- wants every line of that: a spacer here is one line of the four the About
-- block needs at the bottom.
local elsewhereLines = {
    say("Some settings are driven by the game's own controls rather than repeated "
    .. "here, so that the two cannot disagree:",
    "Manche Einstellungen haben die eigenen Regler des Spiels, statt hier "
    .. "wiederholt zu werden, damit beide nicht abweichen:") }
for _, group in ipairs(WOWEE_SETTINGS_ELSEWHERE) do
    elsewhereLines[#elsewhereLines + 1] =
        "|cffffd100" .. group.panel .. "|r  ..  " .. table.concat(group.names, ", ")
end
elsewhereText:SetText(table.concat(elsewhereLines, "\n"))

-- What this build is. The version comes from the client rather than being
-- written here, where it would go stale the first time a tag was cut.
local aboutTitle = root:CreateFontString(nil, "ARTWORK", "GameFontNormalSmall")
aboutTitle:SetPoint("TOPLEFT", 16, -341) -- needs 15
aboutTitle:SetText(say("About", "Über"))

local aboutRule = root:CreateTexture(nil, "ARTWORK")
aboutRule:SetTexture("Interface\\Buttons\\WHITE8X8")
aboutRule:SetVertexColor(0.5, 0.42, 0.22, 0.7)
aboutRule:SetWidth(CONTENT_WIDTH)
aboutRule:SetHeight(1)
aboutRule:SetPoint("TOPLEFT", 16, -359) -- needs 2

local aboutText = root:CreateFontString(nil, "ARTWORK", "GameFontHighlightSmall")
aboutText:SetPoint("TOPLEFT", 16, -369) -- needs 58
aboutText:SetWidth(CONTENT_WIDTH)
aboutText:SetJustifyH("LEFT")
aboutText:SetJustifyV("TOP")
-- The terms, on the page a player actually opens.
--
-- They were in LICENSE and nowhere else, and the README went on saying plain
-- MIT for two months after the restriction was added. A licence nobody is
-- shown is one nobody knows about, and this is the one screen in the client
-- that says what this software is.
aboutText:SetText(say("WoWee, a World of Warcraft client\n", "WoWee, ein World-of-Warcraft-Client\n")
    .. (WoweeVersion and WoweeVersion() or "") .. "\n"
    .. say("MIT, less commercial game use. See LICENSE.\n",
           "MIT, ohne kommerzielle Spielnutzung. Siehe LICENSE.\n")
    .. "Kelsi Davis  ..  |cff66b3ffgithub.com/IchbinkeinReh/WoWee|r")

-- Find a setting without knowing which panel it is on.
--
-- Seventy-odd settings across twelve panels is enough that a player looking
-- for one has to guess, and guessing wrong twice is how a setting comes to be
-- reported missing. Typing here lists what matches and, more to the point,
-- says which panel each one is on.
local searchTitle = root:CreateFontString(nil, "ARTWORK", "GameFontNormalSmall")
searchTitle:SetPoint("TOPLEFT", 16, -90) -- needs 15
searchTitle:SetText(say("Find a setting", "Einstellung finden"))

local searchRule = root:CreateTexture(nil, "ARTWORK")
searchRule:SetTexture("Interface\\Buttons\\WHITE8X8")
searchRule:SetVertexColor(0.5, 0.42, 0.22, 0.7)
searchRule:SetWidth(CONTENT_WIDTH)
searchRule:SetHeight(1)
searchRule:SetPoint("TOPLEFT", 16, -108) -- needs 2

local searchBox = CreateFrame("EditBox", "WoweeOptionsSearchBox", root, "InputBoxTemplate")
searchBox:SetPoint("TOPLEFT", 22, -116) -- needs 22
searchBox:SetWidth(280)
searchBox:SetHeight(20)
searchBox:SetAutoFocus(false)

-- Named, so what the search decided can be read back from outside - the
-- headless runner cannot enumerate a frame's regions.
local searchResults = root:CreateFontString("WoweeOptionsSearchResults",
                                           "ARTWORK", "GameFontHighlightSmall")
searchResults:SetPoint("TOPLEFT", 16, -144) -- needs 87
searchResults:SetWidth(CONTENT_WIDTH)
searchResults:SetJustifyH("LEFT")
searchResults:SetJustifyV("TOP")

local function lower(text)
    return tostring(text):lower()
end

local function runSearch(query)
    query = lower(query)
    if query == "" then
        searchResults:SetText("")
        return
    end
    local found, shown, byName = 0, {}, 0
    -- The heading a row sits under counts as a name for it. "Anti-aliasing" is
    -- how the setting is spelled everywhere except in this client, where the
    -- control is called Multisampling and the key has no hyphen - so the term a
    -- player actually types matched neither, and the row above the one they
    -- wanted was the one that answered.
    --
    -- An empty section continues the one above, so the heading is tracked down
    -- the list rather than read off each row: FXAA has no section of its own
    -- and is still found by searching for anti-aliasing.
    local heading, headingShown = "", ""
    for _, setting in ipairs(list) do
        if setting.section and setting.section ~= "" then
            heading = setting.section
            headingShown = setting.sectionlabel or heading
        end
        -- The tooltip counts too. It is the sentence saying what the setting
        -- does, it is already in the schema, and it is where the words a
        -- player reaches for live when the label is the client's word for the
        -- thing: FXAA is found by "edges" because its own description says it
        -- smooths them.
        local named = lower(setting.label):find(query, 1, true) or
                      lower(setting.key):find(query, 1, true) or
                      lower(heading):find(query, 1, true) or
                      lower(headingShown):find(query, 1, true)
        local described = not named and lower(setting.tooltip or ""):find(query, 1, true)
        if named or described then
            found = found + 1
            -- Named before described, because only five are shown and they are
            -- shown in the order the schema has them - so without this a
            -- setting called what was typed could sit below five whose
            -- descriptions merely mention it, and not be shown at all. Reading
            -- the descriptions is what made that possible: "the" matched almost
            -- nothing before and matches forty-five settings now.
            local line = "|cffffd100" .. setting.label .. "|r  in  " ..
                         (setting.categorylabel or setting.category)
            if named then
                byName = byName + 1
                table.insert(shown, byName, line)
            else
                shown[#shown + 1] = line
            end
        end
    end
    -- The ones the game's own panels drive, from the same list the block below
    -- is built from. A player who types "view distance" is told where it is
    -- rather than that it does not exist.
    for _, group in ipairs(WOWEE_SETTINGS_ELSEWHERE or {}) do
        for _, name in ipairs(group.names) do
            if lower(name):find(query, 1, true) then
                found = found + 1
                if found <= 5 then
                    shown[#shown + 1] = "|cffffd100" .. name ..
                                        say("|r  in the game's own  " .. group.panel .. "  panel",
                                            "|r  im Spielfenster  " .. group.panel)
                end
            end
        end
    end

    -- Trimmed here rather than while collecting, because the ones named after
    -- what was typed are put in front of the ones that only mention it - and
    -- which those are is not known until the walk is done.
    while #shown > 5 do table.remove(shown) end

    if found == 0 then
        searchResults:SetText(say("|cff909090No setting matches that.|r",
                                  "|cff909090Keine Einstellung passt dazu.|r"))
    elseif found > 5 then
        searchResults:SetText(table.concat(shown, "\n") ..
            "\n|cff909090" .. say("... and ", "... und ") .. (found - 5) .. say(" more", " weitere") .. "|r")
    else
        searchResults:SetText(table.concat(shown, "\n"))
    end
end

searchBox:SetScript("OnTextChanged", function(self) runSearch(self:GetText()) end)
searchBox:SetScript("OnEscapePressed", function(self) self:SetText("") self:ClearFocus() end)

root.okay = function() end
root.cancel = function() end
root.default = function() end
root.refresh = function() end
-- The Game tab, not the AddOns one. This is the client's own settings, not an
-- addon's, and the AddOns tab is two levels down from the button a player
-- presses.
InterfaceOptions_AddCategory(root)

-- The headings first: a category can only nest under a name already in that
-- frame's list.
if VideoOptionsFrame then
    addHostHeading(VideoOptionsFrame,
        say("This client's own graphics settings, under the headings below. "
        .. "The window size is in this client's settings window, on its Video tab.",
        "Die eigenen Grafikeinstellungen dieses Clients, unter den Überschriften "
        .. "unten. Die Fenstergröße steht im Einstellungsfenster dieses Clients, "
        .. "auf seinem Reiter Video."))
end
if AudioOptionsFrame then
    addHostHeading(AudioOptionsFrame,
        say("This client's own sound settings, under the headings below: the "
        .. "master, music, ambience and effects volumes with the rest.",
        "Die eigenen Soundeinstellungen dieses Clients, unter den Überschriften "
        .. "unten: Gesamt-, Musik-, Umgebungs- und Effektlautstärke und alles Übrige."))
end

-- Backwards, because a nested category is inserted directly after its parent:
-- registering in schema order would list them in the opposite one.
for i = #order, 1, -1 do
    buildPanel(order[i], byCategory[order[i]])
end

-- Each window that hosts our pages notes them all as it opens (openedByWindow).
for _, name in ipairs({ "VideoOptionsFrame", "AudioOptionsFrame", "InterfaceOptionsFrame" }) do
    local frame = _G[name]
    if frame and frame.HookScript then
        frame:HookScript("OnShow", function() snapshotWindow(frame) end)
    end
end

-- Open, rather than folded away behind a plus sign.
--
-- Nesting a category hides it: AddCategory marks the new parent collapsed and
-- every child hidden, which is right for the game's own sub-panels and wrong
-- here. Everything this client adds is nested, so a player who opened Video
-- looking for it would find one row reading WoWee and nothing else - the same
-- thing as missing, which is how it was reported.
--
-- This is the state the toggle leaves them in, written directly because there
-- is no button to click yet: the parents are open and the children are not
-- hidden. Clicking the toggle still folds them away afterwards.
table.insert(headings, root)
for _, heading in ipairs(headings) do
    heading.collapsed = false
end
for _, panel in ipairs(registered) do
    panel.hidden = false
end
if VideoOptionsFrame and VideoOptionsFrame.categoryFrame then
    VideoOptionsFrame.categoryFrame:update()
end
if AudioOptionsFrame and AudioOptionsFrame.categoryFrame then
    AudioOptionsFrame.categoryFrame:update()
end
if InterfaceCategoryList_Update then InterfaceCategoryList_Update() end
)LUA";

/// The five uvars the panels declare but uvarInfo never registered.
///
/// A panel control names its global in self.uvar, but uvarInfo in
/// interfaceoptionsframe.lua is the only thing that creates one. Five names had
/// no entry, so each global stayed nil - and nil is neither "1" nor "0", so
/// both arms of every test on them were dead code:
///
///   MAP_QUEST_DIFFICULTY   7 sites in WorldMapFrame; titles never coloured
///   AUTO_QUEST_PROGRESS    a quest whose progress changed was never watched
///   CONSOLIDATE_BUFFS      the consolidation box never took a buff
///   ENABLE_COLORBLIND_MODE a dozen readers including every money frame
///   WATCH_FRAME_WIDTH      worse than dead - WatchFrame_SetWidth(nil) misses
///                          the == "0" arm and forces the tracker wide
///
/// This runs after InterfaceOptionsFrame_OnLoad has already called
/// InitializeUVars, so registering the entry is not enough on its own: the
/// pass that would have seeded the global is behind us. Each one is seeded
/// here as well, and the entry is what keeps it right from the next load on.
inline constexpr const char* kMissingUVarsLua = R"LUA(
local kMissing = {
    {"MAP_QUEST_DIFFICULTY", "mapQuestDifficulty", "1", "MAP_QUEST_DIFFICULTY_TEXT"},
    {"AUTO_QUEST_PROGRESS", "autoQuestProgress", "1", "AUTO_QUEST_PROGRESS_TEXT"},
    {"CONSOLIDATE_BUFFS", "consolidateBuffs", "0", "CONSOLIDATE_BUFFS_TEXT"},
    -- No _TEXT string exists for this one, and the event field is optional.
    {"ENABLE_COLORBLIND_MODE", "colorblindMode", "0", nil},
    {"WATCH_FRAME_WIDTH", "watchFrameWidth", "0", "WATCH_FRAME_WIDTH_TEXT"},
}
if type(uvarInfo) == "table" then
    for _, e in ipairs(kMissing) do
        local uvar, cvar, default, event = e[1], e[2], e[3], e[4]
        if not uvarInfo[uvar] then
            uvarInfo[uvar] = { default = default, cvar = cvar, event = event }
        end
        local v = GetCVar(cvar)
        if v == nil or v == "" then
            v = default
        end
        _G[uvar] = v
    end
end
-- The tracker takes its width from the global at load and was handed nil.
if WatchFrame_SetWidth then
    WatchFrame_SetWidth(WATCH_FRAME_WIDTH)
end
)LUA";

/// Controls for things this client does not do, taken out of the panels.
///
/// These used to be greyed with a reason in the tooltip. A disabled row is
/// still a row: the player reads it, works out whether it matters, and skips
/// it, and a page of those is harder to use than a shorter page of settings
/// that work. So they are removed, and the reason each one cannot work is kept
/// here as a comment for whoever wonders later.
///
/// Removing a row is not hiding it. The panels stack their controls by
/// anchoring each to the one above, so hiding one alone leaves the hole it
/// occupied and everything below it stays where it was. Anything anchored to a
/// removed control is re-anchored past it first, carrying the offsets so the
/// spacing closes up.
///
/// Two whole categories go rather than their contents: every control on them
/// is for a feature this client has none of, and an empty page in the list is
/// the same puzzle as a disabled row.
/// Take the compass "N" off the minimap.
///
/// It is anchored to the centre of the minimap and lifted 67 points, which in
/// the stock layout puts it on the rim above the dial. This client draws its
/// zone name across that same band, so the tag sits on top of the text and
/// makes it unreadable.
///
/// Hidden rather than moved: the minimap here does not rotate - north is always
/// up - so the marker is telling the player something the dial already says.
/// Minimap_UpdateRotationSetting shows it again every time the rotation setting
/// is touched, so the hide is hooked onto that rather than done once.
inline constexpr const char* kAboutMenuLua = R"LUA(
-- An About entry in the game menu, between Exit Game and Return to Game.
--
-- The client already says who wrote it and where it lives, on a panel of its
-- own that the game menu has no button for. This is the same three facts
-- where a player would look for them, taken from the same places rather than
-- typed again: the version comes from the build, so cutting a tag moves it.
-- rawget, not _G[...]: an unknown global answers with a stand-in table here,
-- so reading one to ask whether it exists says yes every time - which is how
-- this snippet spent its first run returning at the first line.
if not GameMenuFrame or rawget(_G, "GameMenuButtonWoweeAbout") then return end

local kURL = "https://github.com/IchbinkeinReh/WoWee"
local kAuthor = "Kelsi Davis"

-- In the client's language, as the options panels are.
local german = GetLocale and GetLocale() == "deDE"
local kBlurb = german and "Ein Client für World of Warcraft, von Grund auf neu geschrieben."
    or "A World of Warcraft client, written from scratch."
local kBy = german and "von " or "by "
local kOpen = german and "Im Browser öffnen" or "Open in Browser"
local kAbout = german and "Über WoWee" or "About WoWee"

local function showAbout()
    local frame = rawget(_G, "WoweeAboutFrame")
    if not frame then
        -- DialogBoxFrame is the interface's own bordered box, and it brings
        -- the OKAY button that closes it.
        frame = CreateFrame("Frame", "WoweeAboutFrame", UIParent, "DialogBoxFrame")
        frame:SetWidth(400)
        frame:SetHeight(230)
        frame:SetPoint("CENTER")
        frame:SetFrameStrata("FULLSCREEN_DIALOG")

        local title = frame:CreateFontString(nil, "ARTWORK", "GameFontNormalLarge")
        title:SetPoint("TOP", frame, "TOP", 0, -22)
        title:SetText("WoWee")

        local version = frame:CreateFontString(nil, "ARTWORK", "GameFontHighlight")
        version:SetPoint("TOP", title, "BOTTOM", 0, -10)
        version:SetText(WoweeVersion and WoweeVersion() or "")

        local blurb = frame:CreateFontString(nil, "ARTWORK", "GameFontNormalSmall")
        blurb:SetPoint("TOP", version, "BOTTOM", 0, -14)
        blurb:SetText(kBlurb)

        local author = frame:CreateFontString(nil, "ARTWORK", "GameFontNormal")
        author:SetPoint("TOP", blurb, "BOTTOM", 0, -14)
        author:SetText(kBy .. kAuthor)

        local link = frame:CreateFontString(nil, "ARTWORK", "GameFontHighlightSmall")
        link:SetPoint("TOP", author, "BOTTOM", 0, -12)
        link:SetText(kURL)
        link:SetTextColor(0.4, 0.7, 1.0)

        local open = CreateFrame("Button", "WoweeAboutOpenButton", frame,
                                 "UIPanelButtonTemplate")
        open:SetWidth(150)
        open:SetHeight(22)
        open:SetPoint("TOP", link, "BOTTOM", 0, -12)
        open:SetText(kOpen)
        open:SetScript("OnClick", function()
            -- Refused rather than silently dropped: a browser that will not
            -- start is worth a line, since the address is on screen to copy.
            if not (WoweeOpenURL and WoweeOpenURL(kURL)) then
                if DEFAULT_CHAT_FRAME then
                    DEFAULT_CHAT_FRAME:AddMessage("WoWee: " .. kURL)
                end
            end
        end)

        -- Escape closes it, as it does every dialog the interface owns.
        if UISpecialFrames then tinsert(UISpecialFrames, "WoweeAboutFrame") end
    end
    frame:Show()
    frame:Raise()
end

local about = CreateFrame("Button", "GameMenuButtonWoweeAbout", GameMenuFrame,
                          "GameMenuButtonTemplate")
about:SetText(kAbout)
about:SetPoint("TOP", GameMenuButtonQuit, "BOTTOM", 0, -1)
about:SetScript("OnClick", function()
    HideUIPanel(GameMenuFrame)
    showAbout()
end)

-- Return to Game keeps its gap below the list, and the frame grows by exactly
-- the row that was added - one button and the single unit between buttons.
GameMenuButtonContinue:ClearAllPoints()
GameMenuButtonContinue:SetPoint("TOP", about, "BOTTOM", 0, -16)
local rowHeight = about:GetHeight() or 21
GameMenuFrame:SetHeight((GameMenuFrame:GetHeight() or 240) + rowHeight + 1)
)LUA";

inline constexpr const char* kMinimapNorthTagLua = R"LUA(
-- Both of them, because which one is showing depends on a CVar.
--
-- Minimap_UpdateRotationSetting shows the compass ring when rotateMinimap is 1
-- and the plain N tag when it is 0, and hides the other. Taking only the N tag
-- away left the compass - which carries its own N at the top - sitting over the
-- zone name on any config with rotation turned on, which is what was still
-- being seen after the first attempt at this.
for _, name in ipairs({ "MinimapNorthTag", "MinimapCompassTexture" }) do
local tag = _G[name]
if tag then
    if tag.Hide then tag:Hide() end
    if tag.SetAlpha then tag:SetAlpha(0) end
    -- Take the Show away rather than racing it.
    --
    -- Hiding it once and hooking Minimap_UpdateRotationSetting was not enough:
    -- this snippet runs while the interface is still coming up, so the hook
    -- either found no function to attach to yet or the tag was shown again by
    -- one of the other paths that touch it, and the N was back over the zone
    -- name by the time anyone looked. A texture that cannot be shown stays
    -- hidden whoever asks.
    tag.Show = function() end
end
end
)LUA";

// A DELIBERATE DEPARTURE from the client, by the user's wish (2026-11-26; listed
// with T339's in fixes.md): the pet bar is shown again as soon as a vehicle is
// left. In the client the bar stays away after a vehicle on this realm (seen in the
// original by the user; /reload brings it back): UNIT_EXITING_VEHICLE comes out
// of the move's handler before the pet's SMSG_PET_SPELLS, so its PET_BAR_UPDATE
// finds MainMenuBar busy, and PetActionBarFrame.mode stays the "hide" of the
// entry's slide (petactionbarframe.lua 195-228). Here, once the vehicle's
// interface is gone and the main bar has stopped sliding, a pet with actions
// has its bar put up with a finished slide - after a change of seats too, and
// for any later pet - waiting up to ten seconds for the pet to come.
inline constexpr const char* kPetBarAfterVehicleLua = R"LUA(
if PetActionBarFrame and CreateFrame then
    local pending, waited = false, 0
    local watcher = CreateFrame("Frame")
    watcher:RegisterEvent("UNIT_EXITED_VEHICLE")
    watcher:RegisterEvent("UNIT_EXITING_VEHICLE")
    watcher:SetScript("OnEvent", function(self, event, unit)
        if unit == "player" then pending, waited = true, 0 end
    end)
    watcher:SetScript("OnUpdate", function(self, elapsed)
        if not pending then return end
        waited = waited + (elapsed or 0)
        if waited > 10 then pending = false return end
        if UnitHasVehicleUI("player") or (MainMenuBar and MainMenuBar.busy) then return end
        if not PetHasActionBar() then return end
        local bar = PetActionBarFrame
        if (bar.showgrid or 0) == 0 and not (bar:IsShown() and bar.mode == "show") then
            bar.mode = nil
            ShowPetActionBar(true)
            bar.mode = "show"
            bar.completed = 1
            bar.slideTimer = bar.timeToSlide or PETACTIONBAR_SLIDETIME
        end
        pending = false
    end)
end
)LUA";

inline constexpr const char* kWorldMapFitLua = R"LUA(
-- The full-size world map is laid out on WorldMapPositioningGuide, 1024 by 768
-- units, and WorldMapFrame_OnShow scales it with SetupFullscreenScale - which
-- is the client's own now, and fills the height of the screen as the client's
-- does at any interface scale. Neither runs again when the window or the scale
-- changes while the map is open, and there is no event for the latter, so it
-- is asked again then, and when the map changes size. The windowed map sits
-- in UIParent and takes the interface scale like everything else there, so it
-- is put back to 1 rather than keeping the full-size map's.
if WorldMapFrame and WorldMapFrame.HookScript and SetupFullscreenScale then
    local fitted = nil
    local function fit()
        local w, h = GetScreenWidth(), GetScreenHeight()
        if not w or not h or w <= 0 or h <= 0 then return end
        local windowed = WORLDMAP_SETTINGS ~= nil and
                         WORLDMAP_SETTINGS.size == WORLDMAP_WINDOWED_SIZE
        local key = string.format("%.1f:%.1f:%s", w, h, tostring(windowed))
        if key == fitted then return end
        fitted = key
        if windowed then
            WorldMapFrame:SetScale(1)
        else
            SetupFullscreenScale(WorldMapFrame)
        end
    end
    WorldMapFrame:HookScript("OnShow", function() fitted = nil; fit() end)
    WorldMapFrame:HookScript("OnUpdate", fit)
end
)LUA";

/// Move the coin amounts off the coins, and take off the coin textures the
/// interface adds - the money bar this client draws already has them in its
/// own art, and the second set reads as letters after each number.
/// Populating a dropdown is not opening one, so it does not get the sound.
///
/// UIDropDownMenu_Initialize calls its initialize function straight away -
/// stock behaviour, not ours - and every unit frame's initializer ends in
/// UnitPopup_ShowMenu, which finishes with PlaySound("igMainMenuOpen"). The
/// player frame, four party frames and three target frames all initialize when
/// the player enters the world, so eight copies of uEscapeScreenOpen.wav land
/// inside thirty milliseconds and stack into one loud hit.
///
/// The real client makes the same calls and is silent: they happen behind a
/// loading screen with the sound system not yet up. Ours has audio running by
/// then, so the difference is audible and reads as a jump scare.
///
/// This is the half that catches the initializers driven by the world-entry
/// packet, which arrives long after the interface has loaded. The load itself
/// is covered from C by LuaEngine::setUiSoundsSuppressed, because no script of
/// ours can run early enough for that.
///
/// Hooked rather than edited into unitpopup.lua, so the interface's own files
/// stay Blizzard's. Restored through pcall, so an initializer that raises
/// cannot leave every interface sound muted for the session.
/// Ask before keeping a new interface scale, and put the old one back if
/// nobody answers.
///
/// The scale applies as the slider moves - that is the shipped behaviour, and
/// it is what makes the control usable at all. It also means a scale you
/// cannot read is applied before you can decide whether you want it, and the
/// way out of that is the options frame you have just made unreadable.
/// Up to WidgetTree::kFitUserScale the frames still fit; past it, up to the
/// user's ceiling of 2.0 (kMaxUserScale), they may not, and this is the
/// defence: fifteen seconds to say keep, or it goes back.
///
/// StaticPopup already implements exactly this - StaticPopup_OnUpdate calls
/// OnCancel with the reason "timeout" when timeleft runs out - so the dialog
/// is a registration rather than a mechanism. The countdown in the text is
/// ours, because the live update in StaticPopup_OnUpdate only runs for a
/// hardcoded list of dialog names; the dialog's own OnUpdate is called for
/// everything, so the number is written from there.
///
/// Hooked, not edited into videooptionspanels.lua: the interface data is
/// extracted game content and not somewhere our changes can live.
/// Put the Gamma slider on the scale its own value is measured in.
///
/// ResolutionPanelOptions.gamma offers -0.5 to 0.5. GetGamma answers 1 for a
/// neutral screen, so the slider sat past its own maximum, and every position
/// on it sent a number GameScreen::setGamma clamps to nearly black - the
/// control was unusable in both directions at once.
///
/// This cannot go through kCVarRanges like the view distance and camera
/// distance sliders did. Those are registered with a `cvar`, and
/// BlizzardOptionsPanel_OnEvent consults GetCVarMin/GetCVarMax only for
/// controls that have one; the gamma slider carries a `label` instead and is
/// always given the table's own numbers. So the table is what has to change,
/// and it is changed here rather than in videooptionspanels.lua because the
/// interface data is extracted game content and not ours to keep edits in.
///
/// The ceiling is what setGamma can hold - brightness runs 0 to 100 and gamma
/// is that over 50. The floor is Blizzard's own 0.3, so one drag to the left
/// cannot black the screen out.
inline constexpr const char* kOptionRangeFixesLua = R"LUA(
if ResolutionPanelOptions and ResolutionPanelOptions.gamma then
    ResolutionPanelOptions.gamma.minValue = 0.3
    ResolutionPanelOptions.gamma.maxValue = 2.0
    ResolutionPanelOptions.gamma.valueStep = 0.05
end

-- Shadow Quality is chosen when the shadow map is built, which is at start-up,
-- so it takes effect on the next run. The shipped table does not say so - the
-- original client could change it live - and a setting that silently waits for
-- a restart is indistinguishable from one that does nothing. Marked the same
-- way Texture Filtering already is, so the panel puts the requirement in the
-- control's own tooltip.
if EffectsPanelOptions and EffectsPanelOptions.extShadowQuality then
    EffectsPanelOptions.extShadowQuality.gameRestart = 1
    EffectsPanelOptions.extShadowQuality.tooltipRequirement = OPTION_RESTART_REQUIREMENT
end
)LUA";

/// The client's two video pages out of the Video options (user,
/// 2026-12-03). They sat in the same list as this client's own Graphics,
/// Shadows, Detail and Display pages, two sets of controls for the same
/// settings.
///
/// VideoOptionsEffectsPanel ('Effects', EFFECTS_LABEL): what does something
/// here is a row on one of those pages, on the same CVar - quality preset,
/// farclip, particle and environment detail, ground clutter and its radius,
/// texture filtering, weather, specular and full-screen glow, shadow quality
/// and death effect. Terrain and texture detail, player texture detail and
/// projected textures do nothing in this client and go with the page.
///
/// VideoOptionsResolutionPanel ('Resolution', RESOLUTION_LABEL): vertical
/// sync, windowed mode (the fullscreen row), gamma (brightness) and the
/// interface scale are Display rows, multisampling is Graphics'
/// anti-aliasing, and the window size is the settings window's resolution.
/// Refresh rate, triple buffering, hardware cursor, input lag, maximized,
/// window lock and desktop gamma do nothing in this client and go with it.
///
/// Out of the list is not out of the frame: Okay, Cancel and Defaults still
/// run every registered page, and these would write their controls' values
/// back over what the rows set - so they are given nothing to do. A
/// departure from the client, the user's.
inline constexpr const char* kRetiredVideoPagesLua = R"LUA(
local function nothing() end
for _, panel in ipairs({ VideoOptionsEffectsPanel or false, VideoOptionsResolutionPanel or false }) do
    if panel then
        panel.hidden = true
        if panel.Hide then panel:Hide() end
        panel.okay, panel.cancel, panel.default, panel.refresh = nothing, nothing, nothing, nothing
    end
end
local list = VideoOptionsFrame and VideoOptionsFrame.categoryFrame or VideoOptionsFrameCategoryFrame
if list and list.update then
    list:update()
elseif list and OptionsCategoryFrame_Update then
    OptionsCategoryFrame_Update(list)
end
)LUA";

inline constexpr const char* kDropdownInitSilenceLua = R"LUA(
local realPlaySound = PlaySound
local silent = false
PlaySound = function(...)
    if silent then return end
    return realPlaySound(...)
end

local realInitialize = UIDropDownMenu_Initialize
if realInitialize then
    UIDropDownMenu_Initialize = function(...)
        local was = silent
        silent = true
        local ok, err = pcall(realInitialize, ...)
        silent = was
        if not ok then error(err, 0) end
    end
end
)LUA";

/// The chat box appears or disappears when Chat Style changes.
///
/// The interface reads chatStyle when a chat box is activated or deactivated
/// and at no other time, so without this the tick did nothing until the next
/// time chat was opened and closed - a control that looks broken for as long as
/// anyone watches it. Deactivating is what applies it: that call hides the box
/// for "classic" and leaves it on screen at a third alpha otherwise. The box
/// being typed in is left alone, and in "im" the dock's sending box is shown
/// again after, because in that mode it keeps one.
///
/// Here rather than as a literal inside the settings panel, which is where it
/// was: written as a run of adjacent C++ strings with no separator between
/// them, so the `end` closing the loop ran into the `end` closing the `if` and
/// then into the `if` after it - `endendif` - and the whole thing failed to
/// parse every time the setting was clicked. Nothing compiles a literal like
/// that until the client runs it; a snippet in this file is parsed by
/// test_addon_lua_snippets before it ever reaches a player.
inline constexpr const char* kChatBoxVisibilityLua = R"LUA(
for i = 1, (NUM_CHAT_WINDOWS or 10) do
    local e = _G["ChatFrame" .. i .. "EditBox"]
    if e and not e:HasFocus() then
        ChatEdit_DeactivateChat(e)
        if GetCVar("chatStyle") == "classic" then e:Hide() end
    end
end
if GetCVar("chatStyle") == "im" then
    local send = ChatEdit_ChooseBoxForSend()
    if send and not send:HasFocus() then send:Show() end
end
)LUA";

/// The chat window's Background row shows a colour wheel rather than a swatch.
///
/// The row opens the colour picker, and the square beside it showed the colour
/// it would be editing - which for a chat window is black on a dark menu, a
/// control that looks like nothing at all. A wheel says what the row does.
///
/// Only that row. Every other colour swatch in the interface - the per-channel
/// chat colours, most of all - is showing a colour that is the information, and
/// a wheel there would take it away. The row is found by the function it sets
/// rather than by its label, so a translated interface finds it too.
inline constexpr const char* kChatBackgroundSwatchLua = R"LUA(
if type(UIDropDownMenu_AddButton) == "function" and
   type(FCF_SetChatWindowBackGroundColor) == "function" then
    hooksecurefunc("UIDropDownMenu_AddButton", function(info, level)
        if not info or info.swatchFunc ~= FCF_SetChatWindowBackGroundColor then
            return
        end
        level = level or 1
        local list = _G["DropDownList" .. level]
        if not list or not list.numButtons then return end
        local button = _G["DropDownList" .. level .. "Button" .. list.numButtons]
        local swatch = button and button.GetName and
                       _G[button:GetName() .. "ColorSwatch"]
        local face = swatch and swatch.GetNormalTexture and swatch:GetNormalTexture()
        -- The renderer paints a wheel into any region a ColorSelect names as
        -- one, and that is all this is asking for.
        if face and swatch.SetColorWheelTexture then
            swatch:SetColorWheelTexture(face)
        end
    end)
end
)LUA";

/// Chat lines do not fade.
///
/// ChatFrameTemplate declares displayDuration="120.0", so lines faded two
/// minutes after arriving. Zero means never here. UIErrorsFrame, which
/// declares five seconds, is left alone. Applied to existing windows and to
/// any opened later.
inline constexpr const char* kChatNoFadeLua = R"LUA(
local function hold(frame)
    if frame and frame.SetTimeVisible then
        frame:SetTimeVisible(0)
        -- The real client's own switch for this, in case anything asks it
        -- rather than the duration.
        if frame.SetFading then frame:SetFading(false) end
    end
end

for i = 1, (NUM_CHAT_WINDOWS or 10) do
    hold(_G["ChatFrame" .. i])
end

-- A window opened later gets the same treatment. FCF_OpenNewWindow is what
-- makes one, and it answers the frame it made.
local realOpen = FCF_OpenNewWindow
if type(realOpen) == "function" then
    FCF_OpenNewWindow = function(...)
        local frame = realOpen(...)
        hold(frame)
        return frame
    end
end
)LUA";

/// The chat input box wears the chat window's background.
///
/// Blizzard's box is a pill of its own: UI-ChatInputBorder-Left2, -Mid2 and
/// -Right2 in the background, and a second, brighter set swapped in while it
/// has focus. That art was drawn for a box that appears for as long as a line
/// is being typed and then goes away. Kept on screen - which is what "Chat box
/// always visible" does, and the whole point of it is that there is something
/// to click - it sits under the chat window as a differently-coloured shape
/// that does not belong to it.
///
/// So the box takes the window's own background instead: the same texture, the
/// same vertex colour, the same alpha, read off ChatFrame1Background rather
/// than copied as numbers, so recolouring the window in the chat options moves
/// the box with it.
///
/// The box's own alpha goes to full and stays there. ChatEdit_SetDeactivated
/// puts it at 0.35, which was a third of Blizzard's art and is a third of this
/// background - a strip too faint to read as somewhere to click. What is left
/// to say the box has focus is the header beside it, "Say:", which the
/// interface shows and hides for exactly that.
/// A loot roll window fills itself in again when its item arrives.
///
/// GroupLootFrame_OnShow reads the name, the icon and the quality once, when
/// the window opens, and the window opens the moment the roll starts. This
/// client asks the server what the item is at that same moment, so the answer
/// lands after - and nothing read it again. The window sat there for the whole
/// roll with a blank icon and "Item #43102" where the name goes, which is what
/// a need-or-greed on an unfamiliar drop looked like every time.
///
/// WOWEE_ITEM_INFO_RECEIVED is WoWee's own name for exactly this, and OnShow is the
/// interface's own fill: re-running it is a redraw, not a rewrite of what the
/// window says. Only the windows that are up, and only while a roll is on screen -
/// the query answers hundreds of times over a login and this is nothing to do with
/// any of them.
inline constexpr const char* kLootRollRefreshLua = R"LUA(
local watcher = CreateFrame("Frame")
watcher:RegisterEvent("WOWEE_ITEM_INFO_RECEIVED")
watcher:SetScript("OnEvent", function()
    if type(GroupLootFrame_OnShow) ~= "function" then return end
    for i = 1, (NUM_GROUP_LOOT_FRAMES or 4) do
        local frame = _G["GroupLootFrame" .. i]
        -- rollID is what OnShow asks about; a frame that has none has never
        -- held a roll. OnShow hides a window whose roll has since closed,
        -- which is the right answer for one too.
        if frame and frame.rollID and frame:IsShown() then
            GroupLootFrame_OnShow(frame)
        end
    end
end)
)LUA";

inline constexpr const char* kChatInputBackgroundLua = R"LUA(
local kParts = {"Left", "Mid", "Right", "FocusLeft", "FocusMid", "FocusRight"}

local function paint(box)
    if type(box) ~= "table" or not box.GetName then return end
    local name = box:GetName()
    if not name then return end

    for _, part in ipairs(kParts) do
        local art = _G[name .. part]
        if art and art.Hide then art:Hide() end
    end

    -- The window this box belongs to, which is the one it is anchored under.
    local frame = box.chatFrame or DEFAULT_CHAT_FRAME
    local source = frame and frame.GetName and _G[frame:GetName() .. "Background"]

    local bg = box.woweeBackground
    if not bg then
        bg = box:CreateTexture(nil, "BACKGROUND")
        box.woweeBackground = bg
    end
    -- Exactly as wide as the window above it, and edge for edge with it.
    --
    -- The box is five units wider than its window on each side, because the
    -- art it replaces had rounded ends to fit; the window's own background
    -- runs two units the other way. Inset by the box's five, the strip came out
    -- narrower than the window it sits under by four units a side - two of
    -- window, two of box - which is a step in the outline of what should read
    -- as one panel. Taking the left and right edges from that background
    -- rather than counting insets keeps them together whatever the window is
    -- doing: docked, resized, or dragged somewhere else.
    bg:ClearAllPoints()
    bg:SetPoint("TOP", box, "TOP", 0, -5)
    bg:SetPoint("BOTTOM", box, "BOTTOM", 0, 5)
    if source then
        bg:SetPoint("LEFT", source, "LEFT", 0, 0)
        bg:SetPoint("RIGHT", source, "RIGHT", 0, 0)
    else
        bg:SetPoint("LEFT", box, "LEFT", 5, 0)
        bg:SetPoint("RIGHT", box, "RIGHT", -5, 0)
    end

    if source then
        bg:SetTexture(source:GetTexture())
        local r, g, b = source:GetVertexColor()
        bg:SetVertexColor(r or 0, g or 0, b or 0)
        bg:SetAlpha(source:GetAlpha())
    else
        bg:SetTexture("Interface\\ChatFrame\\ChatFrameBackground")
        bg:SetVertexColor(0, 0, 0)
        bg:SetAlpha(0.25)
    end
    bg:Show()
    box:SetAlpha(1)
end

local function paintAll()
    for i = 1, (NUM_CHAT_WINDOWS or 10) do
        paint(_G["ChatFrame" .. i .. "EditBox"])
    end
end

paintAll()

-- Both of these put the art back: deactivating shows the plain set and drops
-- the alpha, activating shows the focus set. Painted after each, rather than
-- replaced, so the interface keeps deciding when a box is shown and this only
-- decides what it looks like.
if type(ChatEdit_DeactivateChat) == "function" then
    hooksecurefunc("ChatEdit_DeactivateChat", paint)
end
if type(ChatEdit_ActivateChat) == "function" then
    hooksecurefunc("ChatEdit_ActivateChat", paint)
end

-- The chat options recolour the window: same colour, same alpha, and the box
-- follows. FCF_SetWindowColor takes the frame, so the box is found from it.
local function repaintWindow(frame)
    if frame and frame.editBox then paint(frame.editBox) end
end
if type(FCF_SetWindowColor) == "function" then
    hooksecurefunc("FCF_SetWindowColor", repaintWindow)
end
if type(FCF_SetWindowAlpha) == "function" then
    hooksecurefunc("FCF_SetWindowAlpha", repaintWindow)
end

-- A window opened later brings its own box.
local realOpen = FCF_OpenNewWindow
if type(realOpen) == "function" then
    FCF_OpenNewWindow = function(...)
        local frame = realOpen(...)
        if frame and frame.editBox then paint(frame.editBox) end
        return frame
    end
end
)LUA";

inline constexpr const char* kCoinAmountClearanceLua = R"LUA(
-- Colourblind mode off, explicitly.
--
-- It is the one thing in the whole interface that writes a letter beside a
-- coin: MoneyFrame_Update's colourblind branch does SetText(gold ..
-- GOLD_AMOUNT_SYMBOL) and clears the coin pictures, where the ordinary branch
-- writes the amount alone and leaves the coins. Reported as letters next to the
-- coins in the backpack, which is that branch running.
--
-- ENABLE_COLORBLIND_MODE used to be pinned to "0" here. The reason given was
-- that no writer existed - true of the readers, but the writer was supposed to
-- be uvarInfo in interfaceoptionsframe.lua, which had no entry for it. Pinning
-- the value fixed the nil and froze the setting off: the panel's checkbox set
-- the CVar and the global never followed. The uvar is registered now, so this
-- assignment would only overwrite it on the way past.

-- Between an amount and its own coin.
--
-- Small because there is nothing spare: the button is 19 units wide, the coin
-- is 13 of them and the digits about 6, so the two already fill it and every
-- unit here shows. Six was the figure from when the coin was being cleared and
-- the amount had the whole button, and with the coin back it read as a gap
-- almost a digit wide.
--
-- Re-anchoring the buttons to each other as well was tried and put copper two
-- units worse than it started: their spacing is MoneyFrame_Update's own, and it
-- is right.
local kClearance = 2

local function nudge(frameName)
    for _, coin in ipairs({"Gold", "Silver", "Copper"}) do
        local text = _G[frameName .. coin .. "ButtonText"]
        local button = _G[frameName .. coin .. "Button"]
        if text and button then
            -- The amount and its coin, which is how WoW writes money: the
            -- number, then the picture. Only MoneyFrame_Update's colourblind
            -- branch writes a letter instead.
            --
            -- This used to write the letter itself and clear the coin. The
            -- reason was that the sliced coins out of UI-MoneyIcons read as
            -- small marks after each number, back when this client drew its own
            -- money bar and carried coins in its art - so there were two sets
            -- and the interface's own came off. FrameXML owns the money frame
            -- now and draws one set, which renders, and the letters beside them
            -- are what is left over: reported as "1g" against a gold coin.
            --
            -- The clearance this is named for stays. Past the coin's own width,
            -- because the coin is still there to clear.
            local icon = button:GetNormalTexture()
            local iconW = 0
            if icon and icon.GetWidth then iconW = icon:GetWidth() or 0 end
            if iconW > 0 then
                text:ClearAllPoints()
                text:SetPoint("RIGHT", button, "RIGHT", -(iconW + kClearance), 0)
            end
        end
    end
end

local original = MoneyFrame_Update
if type(original) == "function" then
    MoneyFrame_Update = function(frameName, money, ...)
        original(frameName, money, ...)
        -- The frame may be named or handed over as a table, as the original
        -- accepts both.
        local name = frameName
        if type(name) == "table" then name = name:GetName() end
        if name then nudge(name) end
    end
end
)LUA";

/// Rebuild an item tooltip when a modifier goes down or comes up.
///
/// GameTooltip's OnTooltipSetItem is the only place FrameXML asks
/// IsModifiedClick("COMPAREITEMS"), and that script runs when the tooltip is
/// built and never again. Nothing here listens for MODIFIER_STATE_CHANGED on a
/// tooltip - only the state driver, the multicast bar and the paperdoll frame
/// do - because the real client re-fires the tooltip itself in C when a
/// modifier changes. This client fired the event and nothing acted on it, so
/// holding shift before hovering showed a comparison and pressing shift while
/// already hovering did nothing at all, which is the way round anyone actually
/// does it.
///
/// Guarded at every step: an interface without GameTooltip_ShowCompareItem, or
/// a tooltip showing something that is not an item, is left alone.
inline constexpr const char* kTooltipModifierRefreshLua = R"LUA(
local watcher = CreateFrame("Frame")
watcher:RegisterEvent("MODIFIER_STATE_CHANGED")
watcher:SetScript("OnEvent", function()
    if not GameTooltip or not GameTooltip.IsShown or not GameTooltip:IsShown() then
        return
    end
    local id = GameTooltip.__itemId
    if not id or id == 0 then return end
    if IsModifiedClick("COMPAREITEMS") then
        if GameTooltip_ShowCompareItem then
            GameTooltip_ShowCompareItem(GameTooltip, 1)
        end
    else
        -- The comparison goes away with the key, as it does in the real
        -- client. GameTooltip's own OnHide clears these when the tooltip
        -- itself goes, which is a different moment.
        for _, name in ipairs({"ShoppingTooltip1", "ShoppingTooltip2", "ShoppingTooltip3"}) do
            local t = _G[name]
            if t and t.Hide then t:Hide() end
        end
    end
end)
)LUA";

/// Rebuild a tooltip when the item data it was waiting on arrives.
///
/// _GetItemTooltipData answers nothing for an item that is not cached and asks
/// the server for it, so a tooltip built before the reply carries a name and a
/// slot and none of the stats. Nothing rebuilt it when the reply came, so the
/// lines stayed missing until the item was hovered a second time.
///
/// Worst on a comparison, where the item compared against is one the player has
/// worn rather than hovered and so is usually the one not yet known - which is
/// the half of the comparison a player is reading it for.
///
/// Rebuilt only when the item that arrived is the one on screen, or when a
/// comparison is up and the arrival may be the worn item it is showing.
inline constexpr const char* kTooltipItemDataRefreshLua = R"LUA(
local watcher = CreateFrame("Frame")
watcher:RegisterEvent("WOWEE_ITEM_INFO_RECEIVED")
watcher:RegisterEvent("WOWEE_QUEST_QUERY_RECEIVED")
watcher:RegisterEvent("WOWEE_ITEM_NAME_RECEIVED")
watcher:SetScript("OnEvent", function(self, event, a1)
    -- A quest link's tooltip drawn again once the quest is known, shown or
    -- not.
    if event == "WOWEE_QUEST_QUERY_RECEIVED" then
        if __WoweeQuestQueryAnswered then __WoweeQuestQueryAnswered(tonumber(a1)) end
        return
    end
    -- An item name (the item-name cache, which the set block reads) only
    -- draws again the tooltips whose set waits on it.
    local nameOnly = event == "WOWEE_ITEM_NAME_RECEIVED"
    -- A tooltip set from a link before its item was known: set it again now
    -- (see lua_Tooltip_SetHyperlink). The chat link's ItemRefTooltip is the
    -- one this is for - nothing else fills it in.
    local arrivedId = tonumber(a1)
    local waiting = __WoweeLinkTooltipsWaiting
    if arrivedId and waiting and not nameOnly then
        -- Gathered first: setting the link again can put the tooltip back in
        -- the table, and a key added during pairs() is undefined.
        local due = {}
        for tip, id in pairs(waiting) do
            if id == arrivedId then due[#due + 1] = tip end
        end
        for _, tip in ipairs(due) do
            waiting[tip] = nil
            local link = rawget(tip, "__hyperlink")
            if link and tip.IsShown and tip:IsShown() then tip:__WoweeRefillHyperlink(link) end
        end
    end
    -- One that names a set of which this is a piece (see awaitSetPieces).
    local sets = __WoweeSetTooltipsWaiting
    if arrivedId and sets then
        local due = {}
        for tip in pairs(sets) do
            local pieces = rawget(tip, "__setPieces")
            if not pieces then sets[tip] = nil
            elseif pieces[arrivedId] then due[#due + 1] = tip end
        end
        for _, tip in ipairs(due) do
            local link = rawget(tip, "__hyperlink")
            if link and tip.IsShown and tip:IsShown() then tip:__WoweeRefillHyperlink(link) end
        end
    end
    if nameOnly then return end
    if not GameTooltip or not GameTooltip.IsShown or not GameTooltip:IsShown() then
        return
    end
    local shown = GameTooltip.__itemId
    if not shown or shown == 0 then return end
    local arrived = tonumber(a1)
    local comparing = ShoppingTooltip1 and ShoppingTooltip1.IsShown
                      and ShoppingTooltip1:IsShown()
    if arrived and arrived ~= shown and not comparing then return end
    -- The same builder every item setter uses, run again now that the data it
    -- asked for is in hand. Re-firing OnTooltipSetItem alone would redo only
    -- the comparison and leave the stats it was missing still missing.
    if _WoweePopulateItemTooltip then
        _WoweePopulateItemTooltip(GameTooltip, shown)
        GameTooltip:Show()
    end
    if IsModifiedClick("COMPAREITEMS") and GameTooltip_ShowCompareItem then
        GameTooltip_ShowCompareItem(GameTooltip, 1)
    end
end)
)LUA";

}  // namespace addons
}  // namespace wowee
