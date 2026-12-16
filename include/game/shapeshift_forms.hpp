#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace wowee::game {

/// One stance, form or presence a class can take.
///
/// FrameXML's stance bar asks three questions about these and they have to
/// agree with each other: how many there are, what the i-th one looks like,
/// and what casting the i-th one does. Each was answered from its own list.
///
///   GetNumShapeshiftForms counted the known spells out of eight druid forms
///   GetShapeshiftFormInfo  described a fixed six, in a different order
///   CastShapeshiftForm     cast that same fixed six
///
/// So a druid who had learned Aquatic Form or Flight Form - both in the count
/// and in neither of the others - was counted a form the bar could not draw,
/// and every index past the first mismatch described one form and cast
/// another. The bar is built by walking 1..GetNumShapeshiftForms() and calling
/// GetShapeshiftFormInfo on each, so the two have to be the same list.
struct ShapeshiftForm {
    uint32_t spellId;   ///< What casting this form actually casts.
    /// The shapeshift form field's value while it is active: the form's
    /// SpellShapeshiftForm.dbc id (column 0), 0 for one that sets none.
    uint8_t formId;
    const char* name;
    const char* icon;
    /// The spell that takes this button over once learned, 0 for none - the
    /// list's entry is replaced in place, as Dire Bear Form does Bear Form's.
    uint32_t supersededBy = 0;
    /// That spell's name, which the button then shows.
    const char* supersededName = nullptr;
};

/// Every form the given class has, in the order the bar shows them.
///
/// Before WotLK only: from WotLK on the list is the spellbook's (StanceBar).
/// Unfiltered: this is what the class can ever have, not what a character has
/// learned. `knownShapeshiftForms` is what a binding wants.
std::vector<ShapeshiftForm> allShapeshiftForms(uint8_t classId);

/// The forms of `classId` whose spell the player knows, in bar order.
///
/// The filter is not cosmetic. A count fixed per class puts a button on the
/// bar for something the character cannot use - a level 14 priest was offered
/// Shadowform, which is learned at 40 - and an unfiltered index makes the
/// second button describe a form the player has never learned.
template <typename KnownSpells>
std::vector<ShapeshiftForm> knownShapeshiftForms(uint8_t classId, const KnownSpells& known) {
    std::vector<ShapeshiftForm> out;
    for (ShapeshiftForm form : allShapeshiftForms(classId)) {
        if (form.supersededBy != 0 && known.count(form.supersededBy)) {
            form.spellId = form.supersededBy;
            if (form.supersededName) form.name = form.supersededName;
            out.push_back(form);
        } else if (known.count(form.spellId)) {
            out.push_back(form);
        }
    }
    return out;
}

/// What the action bar reads of a SpellShapeshiftForm.dbc row.
struct ShapeshiftFormRow {
    uint32_t bonusActionBar = 0;
    uint32_t flags = 0;
    std::array<uint32_t, 8> presetSpells{};
    /// CreatureType (+0x10): what the form makes its unit, 0 for unchanged.
    uint32_t creatureType = 0;
    /// The attack's icon in it, 0 for the weapon's.
    uint32_t attackIcon = 0;
    /// CombatRoundTime (+0x18): the form's swing, which a power cost of
    /// Attributes 0x400 adds a hundredth of.
    uint32_t combatRoundTime = 0;
    /// CreatureDisplayID[4] (+0x1c): the displays the form shows its unit as, 0
    /// for none.
    std::array<uint32_t, 4> displays{};
};

/// CreatureModelData Flags 0x80: a model the player may ride from.
inline constexpr uint32_t kModelFlagMountable = 0x80;
/// ChrRaces Flags 0x4: a race whose character model the player may ride from.
inline constexpr uint32_t kRaceFlagMountable = 0x4;

/// What the client reads of the player's display.
struct MountShownInput {
    bool inForm = false;
    bool nativeShown = true;   ///< UNIT_FIELD_DISPLAYID is NATIVEDISPLAYID
    /// The display's CreatureDisplayInfoExtra row (ExtendedDisplayInfoID),
    /// its CreatureModelData Flags and its race's ChrRaces Flags.
    bool hasExtra = false;
    uint32_t modelFlags = 0;
    uint32_t raceFlags = 0;
};

/// Whether the player may mount as it is shown - not in a form, and shown as
/// itself, or as a character display (one with an extra row) whose model is
/// flagged 0x80 or whose race is flagged 4. A mount spell or item (aura 78)
/// cast where this fails leaves the form first where autoUnshift lets it.
[[nodiscard]] constexpr bool mayMountAsShown(const MountShownInput& in) {
    if (in.inForm) return false;
    if (in.nativeShown) return true;
    if (!in.hasExtra) return false;
    return (in.modelFlags & kModelFlagMountable) != 0 || (in.raceFlags & kRaceFlagMountable) != 0;
}

/// CreatureModelData Flags 0x4: a character model.
inline constexpr uint32_t kModelFlagCharacter = 0x4;
/// CreatureDisplayInfoExtra Flags 0x1 (+0x4c).
inline constexpr uint32_t kExtraFlagOwnEquipment = 0x1;

/// Whether it is dressed as itself - a character model whose
/// CreatureDisplayInfoExtra row has the flag. It is then the row's race and sex
/// with the player's own skin, face and hair and its own items: the illusions
/// of the Caverns of Time. The rows name no items of their own.
[[nodiscard]] constexpr bool wearsOwnEquipment(uint32_t modelFlags, bool hasExtra, uint32_t extraFlags) {
    return hasExtra && (modelFlags & kModelFlagCharacter) != 0 && (extraFlags & kExtraFlagOwnEquipment) != 0;
}

/// SPELL_AURA_MOD_SHAPESHIFT, the aura a form's spell applies (0x24).
inline constexpr uint32_t kAuraModShapeshift = 36;

/// What the client reads of a learned spell's row for the stance bar.
struct StanceBarRow {
    uint32_t effectAuras[3] = {0, 0, 0};  ///< EffectApplyAuraName (+0x17c)
    uint32_t attrEx2 = 0;                 ///< AttributesEx2 (+0x18)
    int32_t order = 0;                    ///< StanceBarOrder (+0x25c), what the client sorts by
};
/// AttributesEx2 0x10: on the stance bar without shapeshifting - a paladin's
/// auras, a death knight's presences.
inline constexpr uint32_t kAttrEx2StanceBar = 0x10;
/// AttributesEx2 0x2: not on it, shapeshift or not - Ghost Wolf.
inline constexpr uint32_t kAttrEx2NoStanceBar = 0x2;

/// Whether a learned spell goes on the stance bar - one that shapeshifts (any
/// effect's aura 36) or has AttributesEx2 0x10, and not 0x2.
[[nodiscard]] bool onStanceBar(const StanceBarRow& row);

/// The stance bar's spells in bar order, as the spellbook fills it whatever the
/// player's class. Each change is the client's event 0x178,
/// UPDATE_SHAPESHIFT_FORMS.
class StanceBar {
public:
    /// A spell learned. One the bar has already stays where it is; a new one
    /// goes to the end and the bar is sorted. True when the bar changed.
    bool learned(uint32_t spellId, const StanceBarRow& row);
    /// A spell learned in another's place, which takes over that one's button
    /// unsorted, where there is one. True when the bar changed.
    bool superseded(uint32_t oldSpellId, uint32_t spellId, const StanceBarRow& row);
    /// A spell forgotten leaves the bar. True when it was on it.
    bool removed(uint32_t spellId);
    /// The book emptied.
    void clear() { entries_.clear(); }
    [[nodiscard]] std::vector<uint32_t> spells() const;

private:
    struct Entry {
        uint32_t spellId;
        StanceBarRow row;
    };
    static int compare(const Entry& a, const Entry& b);
    void sort();
    std::vector<Entry> entries_;
};

/// SpellShapeshiftForm Flags 0x1: a stance, which the client does not count as
/// a form.
inline constexpr uint32_t kFormFlagStance = 0x1;
/// SpellShapeshiftForm Flags 0x2: a form whose aura the player may not cancel.
inline constexpr uint32_t kFormFlagNoCancel = 0x2;

/// SpellShapeshiftForm Flags 0x8: a form the player keeps an NPC's window open
/// in; entering one without it closes the window.
inline constexpr uint32_t kFormFlagKeepsInteraction = 0x8;

/// SoundEntries 10063 (DruidMorph_Impact_Base): leaving a druid form.
inline constexpr uint32_t kSoundFormLeave = 0x274f;

/// The player is in a form - not none, not a stance. A form with no row is read
/// as none (the client reads past its table).
[[nodiscard]] bool inShapeshiftForm(uint8_t form, const ShapeshiftFormRow* row);

/// In a form without Flags 0x8, the window the player has open with an NPC or
/// object closes.
[[nodiscard]] bool formClosesInteraction(uint8_t form, const ShapeshiftFormRow* row);

/// Leaving cat (1), tree (2), travel (3), aquatic (4), bear (5), dire bear (8),
/// flight (0x1d) or moonkin (0x1f) form for none or a stance plays
/// kSoundFormLeave at the player.
[[nodiscard]] bool formLeaveSound(uint8_t formBefore, bool inFormAfter);

/// What cancelling one of the player's auras does about its form.
enum class FormAuraCancel {
    Send,            ///< CMSG_CANCEL_AURA, nothing more.
    SendFormPending, ///< The form it holds is left at once, then sent.
    Refused,         ///< Not sent at all.
};

/// With a form in effect, each shapeshift effect (aura 36) of the spell names a
/// form by its EffectMiscValue. A form with no row, or one flagged no-cancel,
/// keeps the aura; the form the player is in is left before the server says.
template <typename RowOf>
[[nodiscard]] FormAuraCancel formAuraCancel(uint8_t form, const uint32_t (&effectAuras)[3],
                                            const uint32_t (&effectMisc)[3], RowOf rowOf) {
    if (form == 0) return FormAuraCancel::Send;
    for (int i = 0; i < 3; ++i) {
        if (effectAuras[i] != kAuraModShapeshift) continue;
        const ShapeshiftFormRow* row = effectMisc[i] <= 0xFF ? rowOf(static_cast<uint8_t>(effectMisc[i])) : nullptr;
        if (!row || (row->flags & kFormFlagNoCancel) != 0) return FormAuraCancel::Refused;
        if (effectMisc[i] == form) return FormAuraCancel::SendFormPending;
    }
    return FormAuraCancel::Send;
}

/// A form that brings spells of its own.
[[nodiscard]] bool formHasPresetSpells(const ShapeshiftFormRow& row);

/// The bonus action bar offset: 5 while the bar holds the pet's actions or a
/// form's preset spells, else the form's BonusActionBar, 0 without a form.
[[nodiscard]] uint32_t bonusBarOffset(bool petActionsOnBar, const ShapeshiftFormRow* form);

/// The events the form field's change fires, in order: SPELL_UPDATE_USABLE,
/// ACTIONBAR_UPDATE_STATE and CURRENT_SPELL_CAST_CHANGED, then from the action
/// bar ACTIONBAR_PAGE_CHANGED when the bar leaves the pet's page (5)
/// and UPDATE_BONUS_ACTIONBAR when the offset moved, then
/// UPDATE_SHAPESHIFT_FORM.
[[nodiscard]] std::vector<const char*> formChangeEvents(uint32_t offsetBefore, uint32_t offsetAfter);

/// The client alone: the offset's own events.
[[nodiscard]] std::vector<const char*> bonusBarOffsetEvents(uint32_t offsetBefore, uint32_t offsetAfter);

/// Whether a form's spell is the one in effect: the player carries an aura of
/// it with the positive flag (0x10) set. A shapeshift spell (aura 36) while the
/// form's cancel is pending (+0x9f4) is not, aura or not: `shapeshiftPending`.
template <typename Auras>
[[nodiscard]] bool formSpellActive(const Auras& auras, uint32_t spellId, bool shapeshiftPending = false) {
    if (spellId == 0 || shapeshiftPending) return false;
    for (const auto& aura : auras) {
        if (aura.spellId == spellId && (aura.flags & 0x10) != 0) return true;
    }
    return false;
}

/// GetShapeshiftForm: the 1-based position of the active form, searched from
/// the end of the list; one past the list for a form field that is set but none
/// of the list's; 0 for none.
[[nodiscard]] uint32_t activeShapeshiftIndex(const std::vector<bool>& activeByIndex, uint8_t formField);

}  // namespace wowee::game
