// This client's own chat and system lines, in English and German.
#include "ui/chat/own_chat_text.hpp"

#include <iterator>

namespace wowee {
namespace ui {

namespace {

struct Line {
    ChatText id;
    const char* en;
    const char* de;
};

// In the enum's order; the test checks every id is here once, in place.
constexpr Line kLines[] = {
    {ChatText::AddonNotReady, "Addon system not ready.", "Addon-System nicht bereit."},
    {ChatText::AddonUnavailable, "Addon system unavailable.", "Addon-System nicht verfügbar."},
    {ChatText::FrameXmlCheckLogged, "FrameXML check written to the log.",
     "FrameXML-Prüfung ins Log geschrieben."},

    {ChatText::GpsSentToServer, "Sent to the server: {}", "An den Server gesendet: {}"},
    {ChatText::GpsOnTransport, "On transport {}", "Auf Transport {}"},
    {ChatText::GpsTransportAt, " (entry {}) at {}", " (Eintrag {}) bei {}"},
    {ChatText::GpsTransportOffset, ", offset {}", ", Versatz {}"},
    {ChatText::CamNoCamera, "Camera: no camera to set.", "Kamera: keine Kamera zum Setzen."},
    {ChatText::CamUsage, "Usage: /cam <distance> <pitch> <yaw>, or a Camera: line from /gps",
     "Aufruf: /cam <Abstand> <Neigung> <Gier>, oder eine Kamera:-Zeile von /gps"},
    {ChatText::DaytimeUsage, "Usage: /daytime <hours> | <hh:mm> | off, or a Time: line from /gps",
     "Aufruf: /daytime <Stunden> | <hh:mm> | off, oder eine Zeit:-Zeile von /gps"},
    {ChatText::DaytimeNotSet, "Debug time: not set.", "Debug-Zeit: nicht gesetzt."},
    {ChatText::DaytimeOff, "Debug time: off - the server's time of day again.",
     "Debug-Zeit: aus - wieder die Tageszeit des Servers."},
    {ChatText::DaytimeAt, "Debug time: {}", "Debug-Zeit: {}"},
    {ChatText::TimeWarpUsage,
     "Usage: /timewarp [seconds] [days] - the time of day runs through that many in-game days (1) in that many "
     "seconds (5)",
     "Aufruf: /timewarp [Sekunden] [Tage] - die Tageszeit läuft so viele Spieltage (1) in so vielen Sekunden (5) "
     "durch"},
    {ChatText::TimeWarpNoRenderer, "Time warp: no world drawn.", "Zeitraffer: keine Welt gezeichnet."},
    {ChatText::TimeWarpStarted, "Time warp: {} in-game days in {} s, from {}.",
     "Zeitraffer: {} Spieltage in {} s, ab {}."},
    {ChatText::TimeWarpStartedOneDay, "Time warp: one in-game day in {} s, from {}.",
     "Zeitraffer: ein Spieltag in {} s, ab {}."},

    {ChatText::MemLowSimulated, "Memory: the system's low-memory notice simulated.",
     "Speicher: Speichermangel-Meldung des Systems nachgestellt."},
    {ChatText::ProfileSettings, "Settings: {}", "Einstellungen: {}"},
    {ChatText::ProfileOn,
     "Frame timing: on. The table fills after a second; /profile dump writes it to the log.",
     "Bildzeitmessung: an. Die Tabelle füllt sich nach einer Sekunde; /profile dump schreibt sie ins Log."},
    {ChatText::ProfileOff, "Frame timing: off.", "Bildzeitmessung: aus."},
    {ChatText::ProfileDump, "Frame timing: the next second's table goes to the log.",
     "Bildzeitmessung: die Tabelle der nächsten Sekunde geht ins Log."},
    {ChatText::ProfileCsvClosed, "Frame timing: CSV closed.", "Bildzeitmessung: CSV geschlossen."},
    {ChatText::ProfileCsvStarted, "Frame timing: one line per section and second to {} until /profile csv off.",
     "Bildzeitmessung: eine Zeile je Abschnitt und Sekunde nach {} bis /profile csv off."},
    {ChatText::ProfileError, "Frame timing: {}", "Bildzeitmessung: {}"},
    {ChatText::ProfileUsage, "Usage: /profile [on|off|dump|csv [path|off]|ablate [report]]",
     "Aufruf: /profile [on|off|dump|csv [Pfad|off]|ablate [report]]"},
    {ChatText::AblateNoRenderer, "Pass ablation: no renderer.", "Pass-Abschaltung: kein Renderer."},
    {ChatText::AblateRunning, "Pass ablation: one is already running.", "Pass-Abschaltung: es läuft schon eine."},
    {ChatText::AblateStarted,
     "Pass ablation: started. Stand still outdoors for about a minute and a half and leave the "
     "camera alone; the table goes to the log, and /perf ablate report shows it here.",
     "Pass-Abschaltung: gestartet. Steht etwa anderthalb Minuten still im Freien und lasst die "
     "Kamera in Ruhe; die Tabelle geht ins Log, und /perf ablate report zeigt sie hier."},
    {ChatText::AblateNoRun, "Pass ablation: no run finished yet.", "Pass-Abschaltung: noch kein Lauf beendet."},

    {ChatText::TransportManagerUnavailable, "Transport manager unavailable.", "Transportverwaltung nicht verfügbar."},
    {ChatText::TransportsActive, "Active transports: {}", "Aktive Transporte: {}"},
    {ChatText::TransportNoRenderInstance, " (NO RENDER INSTANCE)", " (KEINE RENDER-INSTANZ)"},
    {ChatText::TransportBoarded, "Test transport boarded. '/transport leave' leaves it.",
     "Testtransport betreten. '/transport leave' verlässt ihn."},
    {ChatText::TransportSystemUnavailable, "Transport system unavailable.", "Transportsystem nicht verfügbar."},
    {ChatText::TransportLeft, "Transport left.", "Transport verlassen."},
    {ChatText::TransportNone, "You are not on a transport.", "Ihr seid auf keinem Transport."},
    {ChatText::ZoneUnknown, "You are in no known zone.", "Ihr seid in keinem bekannten Gebiet."},
    {ChatText::ZoneIn, "You are in: {}", "Ihr seid in: {}"},

    {ChatText::MaxOutNothing,
     "Max Out: nothing asked for. /maxout for everything but gold, or name parts: "
     "level spells talents skills gear gold.",
     "Max Out: nichts verlangt. /maxout für alles außer Gold, oder Teile nennen: "
     "level spells talents skills gear gold."},
    {ChatText::MaxOutQueued, "Max Out: {} commands queued ({}). The server decides whether you may run them.",
     "Max Out: {} Befehle eingereiht ({}). Der Server entscheidet, ob Ihr sie ausführen dürft."},

    {ChatText::UnstuckUp, "Unstuck: moved up. /unstuckgy takes you to the graveyard.",
     "Befreit: nach oben versetzt. /unstuckgy bringt Euch zum Friedhof."},
    {ChatText::UnstuckGraveyard, "Unstuck: teleported to a safe place.",
     "Befreit: an einen sicheren Ort teleportiert."},
    {ChatText::UnstuckHearth, "Unstuck: teleported to your hearthstone's place.",
     "Befreit: zum Ort Eures Ruhesteins teleportiert."},
    {ChatText::UnstuckNoHearth, "Your hearthstone has no place set.", "Für Euren Ruhestein ist kein Ort gesetzt."},

    {ChatText::RecordingTo, "Recording to {}. /record ends it.", "Aufnahme nach {}. /record beendet sie."},
    {ChatText::RecordingCouldNotStart, "Recording could not start: {}.", "Aufnahme konnte nicht beginnen: {}."},
    {ChatText::RecordingSaved, "Recording saved: {} ({}", "Aufnahme gespeichert: {} ({}"},
    {ChatText::RecordingNoSound, ", no sound", ", ohne Ton"},
    {ChatText::RecordingFramesDropped, ", {} frames dropped", ", {} Bilder ausgelassen"},
    {ChatText::RecordingAborted, "Recording aborted: {}. What was recorded is saved in {}.",
     "Aufnahme abgebrochen: {}. Das Aufgenommene ist in {} gespeichert."},

    {ChatText::PortBotExecuted, "PortBot executed: {}", "PortBot ausgeführt: {}"},
    {ChatText::PortBotHelp, "PortBot: /w PortBot <dest>. Aliases: {}. Also supports '.tele ...' or 'xyz x y z [map [o]]'.",
     "PortBot: /w PortBot <Ziel>. Kurznamen: {}. Versteht auch '.tele ...' oder 'xyz x y z [Karte [o]]'."},
    {ChatText::WhisperNeedsName, "You must specify a player name for whisper.",
     "Zum Flüstern müsst Ihr einen Spielernamen angeben."},
    {ChatText::NotInChannel, "You are not in channel {}.", "Ihr seid nicht in Channel {}."},
    {ChatText::SpellNotKnownRank, "You don't know '{}' (Rank {}).", "Ihr beherrscht '{}' (Rang {}) nicht."},
    {ChatText::SpellUnknown, "Unknown spell: '{}'.", "Unbekannter Zauber: '{}'."},
    {ChatText::ItemNotFound, "Item not found: '{}'.", "Gegenstand nicht gefunden: '{}'."},
    {ChatText::NoUnitMatching, "No unit matching '{}' found.", "Keine Einheit '{}' gefunden."},
    {ChatText::NoTargetMatching, "No target matching '{}' found.", "Kein Ziel '{}' gefunden."},
    {ChatText::MustTargetFocus, "You must target a unit to set as focus.",
     "Ihr müsst eine Einheit anvisieren, um sie als Fokus zu setzen."},
    {ChatText::MustTargetMainTank, "You must target a player to set as main tank.",
     "Ihr müsst einen Spieler anvisieren, um ihn als Haupttank zu setzen."},
    {ChatText::MustTargetMainAssist, "You must target a player to set as main assist.",
     "Ihr müsst einen Spieler anvisieren, um ihn als Hauptassistent zu setzen."},
    {ChatText::MustTargetDuel, "You must target a player to challenge to a duel.",
     "Ihr müsst einen Spieler anvisieren, um ihn zum Duell herauszufordern."},
    {ChatText::MustTargetTrade, "You must target a player to trade with.",
     "Ihr müsst einen Spieler anvisieren, um mit ihm zu handeln."},
    {ChatText::UsageUninvite, "Usage: /uninvite <player name>", "Aufruf: /uninvite <Spielername>"},
    {ChatText::UsageGmotd, "Usage: /gmotd <message>", "Aufruf: /gmotd <Nachricht>"},
    {ChatText::UsagePlayer, "Usage: {} <player>", "Aufruf: {} <Spieler>"},
    {ChatText::UsageName, "Usage: {} <name>", "Aufruf: {} <Name>"},
    {ChatText::UsageFriend, "Usage: /friend add <name> or /friend remove <name>",
     "Aufruf: /friend add <Name> oder /friend remove <Name>"},
    {ChatText::WhoHelp, "Who commands: /who [name/filter], /whois <name>, /online",
     "Wer-Befehle: /who [Name/Filter], /whois <Name>, /online"},
};
static_assert(std::size(kLines) == static_cast<std::size_t>(ChatText::Count),
              "every ChatText needs its line");

constexpr const char* kHelpEn[] = {
    "--- Wowee Slash Commands ---",
    "Chat: /s /y /p /g /raid /rw /o /bg /w <name> /r  /join /leave",
    "Social: /who  /friend add/remove  /ignore  /unignore",
    "Party: /invite  /uninvite  /leave  /readycheck  /mark  /roll",
    "       /maintank  /mainassist  /raidconvert  /raidinfo",
    "       /lootmethod  /lootthreshold",
    "Guild: /ginvite  /gkick  /gquit  /gpromote  /gdemote  /gmotd",
    "       /gleader  /groster  /ginfo  /gcreate  /gdisband",
    "Combat: /cast  /castsequence  /use  /startattack  /stopattack",
    "        /stopcasting  /duel  /forfeit  /pvp  /assist",
    "        /follow  /stopfollow  /threat  /combatlog",
    "Items: /use <item>  /equip <item>  /equipset [name]",
    "Target: /target  /cleartarget  /focus  /clearfocus  /inspect",
    "Movement: /sit  /stand  /kneel  /dismount",
    "Misc: /played  /time  /zone  /loc  /afk  /dnd  /helm  /cloak",
    "      /trade  /score  /unstuck  /logout  /quit  /exit  /ticket",
    "      /screenshot  /difficulty",
    "      /macrohelp  /chathelp  /help  /gmhelp",
    "GM:    .command (dot-prefix sent to server, /gmhelp for list)",
};
constexpr const char* kHelpDe[] = {
    "--- Wowee-Slash-Befehle ---",
    "Chat: /s /y /p /g /raid /rw /o /bg /w <Name> /r  /join /leave",
    "Sozial: /who  /friend add/remove  /ignore  /unignore",
    "Gruppe: /invite  /uninvite  /leave  /readycheck  /mark  /roll",
    "       /maintank  /mainassist  /raidconvert  /raidinfo",
    "       /lootmethod  /lootthreshold",
    "Gilde: /ginvite  /gkick  /gquit  /gpromote  /gdemote  /gmotd",
    "       /gleader  /groster  /ginfo  /gcreate  /gdisband",
    "Kampf: /cast  /castsequence  /use  /startattack  /stopattack",
    "        /stopcasting  /duel  /forfeit  /pvp  /assist",
    "        /follow  /stopfollow  /threat  /combatlog",
    "Gegenstände: /use <Gegenstand>  /equip <Gegenstand>  /equipset [Name]",
    "Ziel: /target  /cleartarget  /focus  /clearfocus  /inspect",
    "Bewegung: /sit  /stand  /kneel  /dismount",
    "Sonstiges: /played  /time  /zone  /loc  /afk  /dnd  /helm  /cloak",
    "      /trade  /score  /unstuck  /logout  /quit  /exit  /ticket",
    "      /screenshot  /difficulty",
    "      /macrohelp  /chathelp  /help  /gmhelp",
    "GM:    .befehl (mit Punkt an den Server, /gmhelp für die Liste)",
};
constexpr const char* kChannelsEn[] = {
    "--- Chat Channel Commands ---",
    "/s [msg]          Say to nearby players",
    "/y [msg]          Yell to a wider area",
    "/w <name> [msg]   Whisper to player",
    "/r [msg]          Reply to last whisper",
    "/p [msg]          Party chat",
    "/g [msg]          Guild chat",
    "/o [msg]          Guild officer chat",
    "/raid [msg]       Raid chat",
    "/rw [msg]         Raid warning",
    "/bg [msg]         Battleground chat",
    "/1 [msg]          General channel",
    "/2 [msg]          Trade channel  (also /wts /wtb)",
    "/<N> [msg]        Channel by number",
    "/join <chan>      Join a channel",
    "/leave <chan>     Leave a channel",
    "/afk [msg]        Set AFK status",
    "/dnd [msg]        Set Do Not Disturb",
};
constexpr const char* kChannelsDe[] = {
    "--- Chat-Channel-Befehle ---",
    "/s [Text]         Sagen, an Spieler in der Nähe",
    "/y [Text]         Schreien, weiter zu hören",
    "/w <Name> [Text]  Einem Spieler flüstern",
    "/r [Text]         Dem letzten Flüstern antworten",
    "/p [Text]         Gruppenchat",
    "/g [Text]         Gildenchat",
    "/o [Text]         Offizierschat der Gilde",
    "/raid [Text]      Schlachtzugschat",
    "/rw [Text]        Schlachtzugswarnung",
    "/bg [Text]        Schlachtfeldchat",
    "/1 [Text]         Allgemeiner Channel",
    "/2 [Text]         Handelschannel  (auch /wts /wtb)",
    "/<N> [Text]       Channel nach Nummer",
    "/join <Channel>   Einem Channel beitreten",
    "/leave <Channel>  Einen Channel verlassen",
    "/afk [Text]       Als abwesend (AFK) markieren",
    "/dnd [Text]       Als nicht stören (DND) markieren",
};
constexpr const char* kMacrosEn[] = {
    "--- Macro Conditionals ---",
    "Usage: /cast [cond1,cond2] Spell1; [cond3] Spell2; Default",
    "State:   [combat] [mounted] [swimming] [flying] [stealthed]",
    "         [channeling] [pet] [group] [raid] [indoors] [outdoors]",
    "Spec:    [spec:1] [spec:2]  (active talent spec, 1-based)",
    "         (prefix no- to negate any condition)",
    "Target:  [harm] [help] [exists] [noexists] [dead] [nodead]",
    "         [target=focus] [target=pet] [target=mouseover] [target=player]",
    "         (also: @focus, @pet, @mouseover, @player, @target)",
    "Form:    [noform] [nostance] [form:0]",
    "Keys:    [mod:shift] [mod:ctrl] [mod:alt]",
    "Aura:    [buff:Name] [nobuff:Name] [debuff:Name] [nodebuff:Name]",
    "Other:   #showtooltip, /stopmacro [cond], /castsequence",
};
constexpr const char* kMacrosDe[] = {
    "--- Makrobedingungen ---",
    "Aufruf: /cast [Bed1,Bed2] Zauber1; [Bed3] Zauber2; Standard",
    "Zustand: [combat] [mounted] [swimming] [flying] [stealthed]",
    "         [channeling] [pet] [group] [raid] [indoors] [outdoors]",
    "Spezialisierung: [spec:1] [spec:2]  (aktive Talentverteilung, ab 1)",
    "         (no- davor kehrt jede Bedingung um)",
    "Ziel:    [harm] [help] [exists] [noexists] [dead] [nodead]",
    "         [target=focus] [target=pet] [target=mouseover] [target=player]",
    "         (auch: @focus, @pet, @mouseover, @player, @target)",
    "Gestalt: [noform] [nostance] [form:0]",
    "Tasten:  [mod:shift] [mod:ctrl] [mod:alt]",
    "Aura:    [buff:Name] [nobuff:Name] [debuff:Name] [nodebuff:Name]",
    "Weiteres: #showtooltip, /stopmacro [Bed], /castsequence",
};
static_assert(std::size(kHelpEn) == std::size(kHelpDe), "/help: as many lines in both");
static_assert(std::size(kChannelsEn) == std::size(kChannelsDe), "/chathelp: as many lines in both");
static_assert(std::size(kMacrosEn) == std::size(kMacrosDe), "/macrohelp: as many lines in both");

}  // namespace

const char* chatText(ChatText id, bool german) {
    const auto i = static_cast<std::size_t>(id);
    if (i >= std::size(kLines)) return "";
    return german ? kLines[i].de : kLines[i].en;
}

std::string chatFormat(ChatText id, bool german, std::initializer_list<std::string> args) {
    const std::string text = chatText(id, german);
    std::string out;
    out.reserve(text.size() + 32);
    auto next = args.begin();
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '{' && i + 1 < text.size() && text[i + 1] == '}' && next != args.end()) {
            out += *next++;
            ++i;
        } else {
            out += text[i];
        }
    }
    return out;
}

const char* const* chatHelpLines(ChatHelp which, bool german, std::size_t& count) {
    switch (which) {
    case ChatHelp::Commands:
        count = std::size(kHelpEn);
        return german ? kHelpDe : kHelpEn;
    case ChatHelp::Channels:
        count = std::size(kChannelsEn);
        return german ? kChannelsDe : kChannelsEn;
    case ChatHelp::Macros:
        count = std::size(kMacrosEn);
        return german ? kMacrosDe : kMacrosEn;
    }
    count = 0;
    return nullptr;
}

// For the test: the id each row was written for, so a row out of place shows.
ChatText chatTextRowId(std::size_t row) { return kLines[row].id; }

}  // namespace ui
}  // namespace wowee
