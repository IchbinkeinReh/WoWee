#pragma once

/**
 * own_chat_text.hpp - this client's own chat and system lines in the
 * client's language.
 *
 * The lines the game sends or the interface prints are already in the
 * client's language. The ones this client adds - its own slash commands'
 * replies, /unstuck, the screen recording, the fallbacks for a missing
 * interface - were written in one language only, German in some places and
 * English in others. Here each has both: German for a deDE client, English
 * for every other locale, the same switch as the settings (settings_i18n).
 *
 * Text that comes from the game data or mirrors the game's own wording is
 * not here; it keeps its own lookup (interfaceString and the like).
 */

#include <cstddef>
#include <initializer_list>
#include <string>

namespace wowee {
namespace ui {

enum class ChatText {
    // Addon system and interface
    AddonNotReady,
    AddonUnavailable,
    FrameXmlCheckLogged,
    // /gps, /cam, /daytime
    GpsSentToServer,
    GpsOnTransport,
    GpsTransportAt,
    GpsTransportOffset,
    CamNoCamera,
    CamUsage,
    DaytimeUsage,
    DaytimeNotSet,
    DaytimeOff,
    DaytimeAt,
    // /timewarp
    TimeWarpUsage,
    TimeWarpNoRenderer,
    TimeWarpStarted,
    TimeWarpStartedOneDay,
    // /mem, /profile
    MemLowSimulated,
    ProfileSettings,
    ProfileOn,
    ProfileOff,
    ProfileDump,
    ProfileCsvClosed,
    ProfileCsvStarted,
    ProfileError,
    ProfileUsage,
    AblateNoRenderer,
    AblateRunning,
    AblateStarted,
    AblateNoRun,
    // /transportinfo, /transport, /zone
    TransportManagerUnavailable,
    TransportsActive,
    TransportNoRenderInstance,
    TransportBoarded,
    TransportSystemUnavailable,
    TransportLeft,
    TransportNone,
    ZoneUnknown,
    ZoneIn,
    // /maxout
    MaxOutNothing,
    MaxOutQueued,
    // /unstuck, /unstuckgy, /unstuckhearth
    UnstuckUp,
    UnstuckGraveyard,
    UnstuckHearth,
    UnstuckNoHearth,
    // Screen recording
    RecordingTo,
    RecordingCouldNotStart,
    RecordingSaved,
    RecordingNoSound,
    RecordingFramesDropped,
    RecordingAborted,
    // Chat input and command fallbacks
    PortBotExecuted,
    PortBotHelp,
    WhisperNeedsName,
    NotInChannel,
    SpellNotKnownRank,
    SpellUnknown,
    ItemNotFound,
    NoUnitMatching,
    NoTargetMatching,
    MustTargetFocus,
    MustTargetMainTank,
    MustTargetMainAssist,
    MustTargetDuel,
    MustTargetTrade,
    UsageUninvite,
    UsageGmotd,
    UsagePlayer,
    UsageName,
    UsageFriend,
    WhoHelp,

    Count
};

/// The line in German (`german`) or English. `{}` in it stands for what
/// chatFormat puts there.
const char* chatText(ChatText id, bool german);

/// The line with each `{}` replaced, in order, by the arguments; a `{}`
/// with no argument left stays as it is.
std::string chatFormat(ChatText id, bool german, std::initializer_list<std::string> args);

/// The lines /help, /chathelp and /macrohelp print.
enum class ChatHelp { Commands, Channels, Macros };
const char* const* chatHelpLines(ChatHelp which, bool german, std::size_t& count);

/// The id the table's row `row` was written for (the test's check that the
/// rows stand in the enum's order).
ChatText chatTextRowId(std::size_t row);

/// Whether this client locale gets the German lines: deDE, as the settings.
inline bool chatLocaleGerman(const std::string& locale) { return locale == "deDE"; }

/// Whether the running client's locale is German (the active expansion's
/// locale); false before there is one.
bool clientChatGerman();

/// chatText / chatFormat in the running client's language.
inline std::string chatText(ChatText id) { return chatText(id, clientChatGerman()); }
inline std::string chatFormat(ChatText id, std::initializer_list<std::string> args) {
    return chatFormat(id, clientChatGerman(), args);
}

}  // namespace ui
}  // namespace wowee
