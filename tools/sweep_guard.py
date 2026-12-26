#!/usr/bin/env python3
"""Run the fast sweeps and fail if any of them gets worse.

A sweep only helps on the day someone runs it. Every fault these catch was
found by hand at least once, and each is the kind that raises nothing, logs
nothing and fails no test - a panel drawn twice, a binding answering short, a
name in a manifest that resolves to nothing, a chunk of bootstrap Lua replacing
the binding underneath it. Left to a person remembering, they come back.

    tools/sweep_guard.py          # report and exit non-zero on a regression
    tools/sweep_guard.py --list   # show the ceilings without running anything
    tools/sweep_guard.py --part 2/4        # one of the parts ctest runs side by side
    tools/sweep_guard.py --verify-parts 4  # every check in exactly one part

Each entry pins a ceiling rather than an exact figure, so a fix that lowers a
count passes and is meant to be followed by lowering the ceiling here - a
ratchet, not a snapshot. Where the honest answer is none, the ceiling is zero
and lowering it is not possible.

These run in about two minutes together (114 s on Windows, 2026-11-15), which
is why they are the ones wired into the build; the slower reports - element
readiness, the unbound global scan, the ungated-draw walk - stay manual. The
line here used to say six of them in under three seconds, and had said so for
long enough that the count was out by a factor of five; then it said about a
minute while the run took nineteen, because seven sweeps had become quadratic
in the tree or started a process per name, and grew with it until ctest's
300 s timeout cut the guard off under a parallel build. A comment about how
much a thing costs stops being true the moment someone adds to it, and this
one is worth keeping honest because it is the argument for what belongs here.
Time a new sweep against the whole tree before adding it to the tables below.
"""
import argparse
import pathlib
import os
import re
import subprocess
import sys

TOOLS = pathlib.Path(__file__).resolve().parent
ROOT = TOOLS.parent

# tool, pattern capturing the count, ceiling, what the count means
CHECKS = [
    # The settings screens are generated from one schema; saving them is not.
    # A setting added to that list appears in both windows, answers its value,
    # applies correctly - and is gone at the next login if nobody wrote it out.
    # Nothing raises, and every other test passes.
    ("settings_persist_check.py",
     r"^(\d+) no field behind it", 0,
     "settings in the schema with no field to store"),
    ("settings_persist_check.py",
     r"^(\d+) never written to the config file", 0,
     "settings that reset at every login"),
    # FrameXML asks whether a frame has a method and means it. A method on the
    # metatable every frame shares makes the question unanswerable, and the
    # branch meant for the few controls that define their own is taken by all
    # of them. This is how every options slider came to read its value off a
    # status bar.
    ("framexml_presence_test_check.py",
     r"^(\d+) presence test\(s\) the shared metatable always passes", 0,
     "presence tests the shared metatable always passes"),
    # The three sound switches are applied by zeroing a channel, and zeroing
    # has no inverse - anything they silence has to be written again by
    # applyAudioVolumes or it stays silent for good. The sound-effects switch
    # zeroed nine managers and eight were restored: the player voice had its
    # enabled flag set and never its volume, so a character lost their speech
    # the first time that switch was turned off.
    ("audio_channel_restore_check.py",
     r"^(\d+) silenced and never turned back up", 0,
     "sound channels silenced with nothing to turn them back up"),
    # A renderer builds its pipeline twice - once in initialize, once in
    # recreatePipelines when the swapchain or the sample count changes - and
    # the two have to describe the same thing. Celestial's did not: no depth
    # test in one and a depth test in the other, so the sun and moon changed
    # behaviour on the first resolution change, long after anyone was looking
    # at the code that caused it.
    ("pipeline_recreate_check.py",
     r"^(\d+) that rebuild a different one", 0,
     "renderers that rebuild a different pipeline than they built"),
    ("settings_persist_check.py",
     r"^(\d+) written but never read back", 0,
     "settings saved to the config file and never loaded"),
    # GameHandler was split into ChatHandler, SocialHandler and the rest, and
    # every move left the original method where it was. Most became forwarders
    # and are still dispatched. Three were not: a second whole implementation
    # of SMSG_NOTIFICATION and SMSG_QUERY_TIME_RESPONSE, and a forwarder no
    # table names. The dead-symbol sweep passes all three, because it matches
    # on the name and the name does have a caller - just not that copy's.
    # register_test_target adds the target to the list the ASAN and UBSan build
    # iterates, and links ws2_32 on Windows. Six targets called add_test and
    # not it: green under ctest, and absent from every sanitised run, which is
    # the one place a test exists to be run.
    # GLSL has no linker here: a function two shaders need is written into
    # both. Seven bodies are duplicated across the seventy-eight shaders, and a
    # copy that drifts compiles and raises nothing - it shades one kind of
    # surface unlike the others, which reads as an art problem.
    # tools/ is a hundred and eight scripts and nothing scanned them. Four
    # parser functions were duplicated across sweeps, two character for
    # character. A sweep with a private copy of a parser does not fail when the
    # copy stops recognising something - it reports fewer findings and goes
    # green for a reason nobody looks at.
    ("tool_duplication_check.py",
     r"^(\d+) function\(s\) written twice across scripts", 0,
     "parsers a sweep keeps its own copy of"),
    ("shader_function_check.py",
     r"^(\d+) whose copies no longer agree", 0,
     "shader functions whose copies no longer agree"),
    ("test_registration_check.py",
     r"^(\d+) that the sanitiser build never sees", 0,
     "tests ctest runs that the sanitiser build never sees"),
    ("handler_twin_check.py",
     r"^(\d+) copy that nothing reaches", 0,
     "handlers left behind in the class they were moved out of"),
    # The block scan reads a twelve-line window and is at zero, and most
    # functions here are shorter than that. Comparing whole bodies instead
    # found five pairs it could not see, including two renderers that had
    # disagreed about a rotation order for a long time.
    ("function_similarity_check.py",
     r"^(\d+) pair\(s\) that are one function written twice", 0,
     "one function written twice under two names"),
    # The other end of copying: not a whole function repeated but one line
    # copied down a run of axes with an edit left unfinished. Every line reads
    # correctly on its own, which is why reading them confirms nothing; what
    # gives it away is the column that stops walking with the others.
    ("copy_paste_axis_check.py",
     r"^(\d+) run\(s\) where one axis disagrees", 0,
     "axes written out per line with one left behind"),
    # A layout column that exists and holds the wrong field. dbc_layout_check
    # asks only whether the column is in the file, which is the easy half: 71
    # is a valid index in a 173-field Spell.dbc and was the wrong one, and no
    # profession window opened on Classic or TBC for as long as the layouts
    # existed. A row id means the same row in every expansion's copy, so the
    # declared column has to match the reference file's better than its
    # neighbours do.
    ("dbc_column_agreement_check.py",
     r"^(\d+) column\(s\) whose neighbour matches", 0,
     "layout columns a neighbouring column matches better"),
    # A diagnostic meant to fire a few times whose counter is advanced under a
    # narrower condition than the one letting it through. One logged every
    # frame of every session - Hellfire has one light volume in range and the
    # counter only moved when a third was pushed - and it cost a formatted
    # write per frame on the main thread, only while the player moved, because
    # the logger folds a line identical to the one before it.
    ("bounded_log_check.py",
     r"^(\d+) bounded log\(s\) whose counter", 0,
     "bounded diagnostics whose counter may never advance"),
    # A sound loaded at every start-up that nothing can trigger. Found 34 of
    # these once, 109 wav files between them, in three kinds: a duplicate of a
    # general path, a fallback nobody could reach, and a feature never
    # finished. They wanted deleting, wiring and deciding respectively - so a
    # hit here is a question rather than a verdict, and the ceiling is zero
    # because every one of them was answerable.
    ("unused_sample_check.py",
     r"^(\d+) sample collection\(s\) loaded and never played", 0,
     "sound samples read from disk that nothing plays"),
    # A checkbox that saves its CVar, reads it back, and changes nothing looks
    # exactly like one that works - it remembers what you chose. 69 of the 198
    # controls in the option panels once had no reader at all; 14 of those were
    # honestly greyed with a reason and the rest have since been implemented or
    # greyed, which is what the ceiling was there to follow down. Zero today, so
    # the bar is at zero: a new control wired to nothing is the thing being
    # watched for, and a ratchet left a slot of slack open reports it a control
    # late.
    #
    # The tool also stopped deciding which files count from a folder name, which
    # is the only reason its numbers could have moved here. Its panel scan globbed
    # FrameXML's own folder and could not see an options panel the newer interface
    # keeps in an addon; its mention scan walked the whole interface tree, 73
    # files more than the client opens (gluexml's 57, the twelve FrameXML files no
    # .toc Include reaches, lcdxml's two, one addon frame's two), so a CVar whose
    # only reader is in a file this client never installs read as alive. Measured,
    # both lists give the same 198 declared CVars and the same zero findings: the
    # arena panel's CVar is declared on a FrameXML panel as well, and the
    # never-loaded focusframe.xml declares names that are declared elsewhere too.
    #
    # What did move is reach. Naming the interface folder rather than its framexml
    # subfolder used to declare no controls at all, because the uvar map and the
    # panel scan were both reached by joining a remembered file name onto the
    # named directory; both spellings print the same line now, and --canary - the
    # planted name nothing reads - passes from either. Note that the guard runs
    # its tools with no arguments, and this one's default is a repository path
    # that does not exist, so on a machine without an installed interface it is
    # one of the skipped rows and this ceiling is for the machine that has one.
    ("dead_setting_check.py",
     r"^settings with no reader and still on a panel: (\d+) of", 0,
     "option panel controls whose CVar nothing reads"),
    # Both halves still write to the chat window. The handler adds a line and
    # fires the event; chatframe.lua's own branch formats the same fact from
    # the event and adds it too, and the player reads it twice.
    # glm arrives with an imported target, and Linux has a system copy that
    # hides a missing link entirely. Every one of these built green here and
    # failed on macOS, one per CI run, because the build stops at the first.
    # Clang calls these -Wunused-private-field and only some versions do: the
    # Windows CI image reported two that clang 18 on Linux does not, so a local
    # build is not a gate for this class. The ceiling is where the count stands
    # today, not an endorsement of it; it exists so the number can only fall.
    # Only fails where the macro is actually passed, so a Windows-only build
    # error for something greppable on any host.
    # Three Windows failures in a row were a POSIX-only function called
    # directly in one place among several that had all remembered the #ifdef.
    ("posix_only_check.py",
     r"^(\d+) called directly instead", 0,
     "POSIX-only calls that break the Windows build"),
    ("lua_arg_after_push_check.py",
     r"^(\d+) ask for an argument after it", 0,
     "Lua bindings that take their own new table for an argument"),
    ("redefined_macro_check.py",
     r"^(\d+) redefined without an #ifndef", 0,
     "macros the build defines, redefined unguarded"),
    ("unused_member_check.py",
     r"^(\d+) members stored and never read", 0,
     "class members stored and never read"),
    # The subset clang's -Wunused-private-field rejects outright, which is a
    # failed Windows build rather than debt. Zero, and it stays there.
    ("unused_member_check.py",
     r"^(\d+) private and never referenced", 0,
     "private members nothing mentions, which fail the Windows build"),
    ("test_glm_link_check.py",
     r"^(\d+) reach glm without it", 0,
     "test targets that build on Linux and fail on macOS"),
    ("chat_line_twice_check.py",
     r"^(\d+) of them written a second time", 0,
     "chat lines the interface already writes"),
    ("handover_halves_check.py",
     r"^(\d+) with no frameXmlOwns gate", 0,
     "elements this client keeps drawing after handing them over"),
    ("handover_halves_check.py",
     r"^(\d+) with no suppression entry", 0,
     "elements FrameXML draws while this client still owns them"),
    # And the same seam the other way: a row hiding a frame with nothing behind
    # it. Seventeen of them, left by handovers that deleted the drawing and not
    # the row, and invisible because suppression is skipped for an owned element
    # and all seventeen were owned by default.
    ("handover_halves_check.py",
     r"^(\d+) suppressed while this client draws nothing", 0,
     "frames hidden with nothing behind them"),
    ("handover_check.py",
     r"^(\d+) call\(s\) naming nothing that exists", 0,
     "interface commands naming a function that does not exist"),
    ("handover_check.py",
     r"^(\d+) action\(s\) acted on in more than one file", 0,
     "keys driving the interface from two places, which cancel out"),
    ("framexml_load_check.py",
     r"^(\d+) that resolve to nothing", 0,
     "manifest entries and script references pointing at no file"),
    # Twenty, and the rise is the sweep seeing more rather than the client
    # doing worse - the same blind spot the argument sweep had: only bindings
    # written as *named* functions were matched, and a lambda has no name, so
    # more than half were never counted. Eight rows appeared and one was real:
    # GetAuctionSellItemInfo answered six values where the sell tab unpacks
    # nine and then does `if totalCount > 1` the moment an item is dropped in,
    # so it raised on a nil instead of showing a slot without stack controls.
    #
    # Of the rest, five are the Battle.net family, which has no server behind it
    # in 3.3.5a; GetGuildTabardFileNames answers nothing and its callers set
    # textures, where nil reads as an empty slot; and GetGossipOptions returns a
    # count it computes, which this sweep reads as zero - the known shape named
    # in its docstring.
    ("framexml_short_returns.py",
     r"^(\d+) binding\(s\) may return short", 0,
     "bindings answering fewer values than the interface unpacks"),
    ("misleading_indent_check.py",
     r"^(\d+) statement\(s\) dressed as though", 0,
     "statements dressed as though a braceless if guarded them"),
    # Seventeen, each read on 2026-08-05 and listed in the tool's docstring.
    # Three are XML namespace boilerplate rather than attributes at all, and
    # the rest divide into "no mechanism here" (texture tiling needs a REPEAT
    # sampler and the UI's is shared and CLAMP_TO_EDGE) and "no consequence"
    # (build metadata on Binding, an async-load hint). The one that came out
    # was motionScriptsWhileDisabled, which was not inert: nothing here ever
    # suppressed motion scripts, so every greyed control answered the mouse.
    #
    # The check splits that list when the client's strings.tsv is its second
    # argument: six of the fifteen - the two Minimap model attributes, the three
    # XML namespace ones and ScrollingMessageFrame's `fade` - are names the
    # client carries nothing for, so that client never read them out of the XML
    # either and they are printed apart. This table runs every sweep with no
    # arguments, so the number checked here is the unsplit fifteen; the ceiling is
    # against that, not the nine.
    #
    # Fifteen, where it was fourteen until the sweep read the files the client
    # loads. One attribute left the list (`debug` on Binding, which is in
    # bindings.xml, a file no .toc Include reaches) and two arrived with the
    # addon frames, which is why the ceiling moved down rather than up.
    ("declared_vs_read_check.py",
     r"attributes declared, (\d+) the emitter never names", 15,
     "XML attributes the emitter never reads"),
    # The other half. An attribute the emitter ignores is a wrong value on a
    # frame; an element it ignores is a frame, region or animation that never
    # exists at all, and nothing says so. Zero, and it has to stay zero - the
    # one case that ever failed was FrameXML's own <Fontstring>, which is a
    # typo for FontString and which the emitter folds before comparing.
    ("declared_vs_read_check.py",
     r"element\(s\) in the files that load, (\d+) the emitter never names", 0,
     "XML elements the emitter never builds"),
    # Eight, not zero, and the number went up because the check started
    # working. It used to accept any "OnX" literal anywhere in src, and the
    # emitter carries a table naming every script type it knows a signature
    # for - so every type read as fired and this reported zero for ever, while
    # OnCursorChanged sat unfired and every multi-line edit box in the
    # interface raised on the first keystroke.
    #
    # Two, and both named: the chat box's input language, which the binding
    # beside it says outright that nothing fires yet, and the tooltip's default
    # anchor. Everything else that once appeared here was the sweep's own
    # blindness - see the comments in the check. It read three again for a
    # moment over OnFinished, which is fired from Lua bootstrap text inside a
    # .cpp through a runner that takes the name quoted
    # (`__WoweeRunScriptSlot(a, 'OnFinished')`); the check did not know that
    # shape, and a sweep blind to one runner reports the whole family dead.
    ("declared_vs_read_check.py",
     r"^(\d+) script type\(s\) declared and never fired", 2,
     "script handlers FrameXML declares that nothing fires"),
    # Thirty-seven, where it was twenty-four until the sweep read the files the
    # client loads: the population went 68 -> 88 names, and the un-mapped list
    # gained thirteen and lost none - AchievementMenuClose/Open, the three
    # AlarmClockWarning*, BarberShop_Sit, Barbershop_Haircut, GM_ChatWarning,
    # the four Glyph_Major*/Minor*, and GuildBankOpenBag.  Those live in the
    # addon frames and in XML script bodies, the two halves of the interface the
    # globs could not see.  Nothing was fixed and no sound was found missing, so
    # this is the same list with longer reach - which is only a harmless way for
    # a ceiling to move if what the count means was measured, so it was.
    #
    # "No hand-written mapping" is not "silent".  PlaySound resolves the name
    # through SoundEntries.dbc case-folded on both sides - ui_sound_manager.cpp
    # upper-cases the table's names as it reads them and upper-cases the key as
    # it looks one up - so 87 of the 88 names the interface asks for reach a row
    # and play.  That is also why `Barbershop_Haircut` is not a miss even though
    # the table spells its row `BarberShop_Haircut`: the difference is case, and
    # neither side keeps case.
    #
    # The one name with no row is `AlarmClockWarning1`.  The 3.3.5 table has
    # AlarmClockWarning2 and AlarmClockWarning3 and no Warning1, and the
    # client binary carries no `AlarmClockWarning` bytes at all - which is the
    # test that settles it: the client whose behaviour this reproduces never
    # asked for that sound either, so it is the newer interface calling a row
    # that only a later table has.  Nothing is missing here, and the ceiling is
    # a bar on the count, not a list of things to implement.
    ("declared_vs_read_check.py",
     r"sound names asked for, (\d+) with no hand-written mapping", 37,
     "UI sounds with no hand-written mapping (the dbc answers most of them)"),
    # "Read as off" is exact, and was checked rather than assumed: pushCvarDefault
    # ends in a catch-all answering "0", so an unlisted CVar comes back "0" and
    # GetCVarBool false. Nothing here reads nil, and nothing raises.
    #
    # Which makes the remainder safe rather than urgent. A setting whose real
    # default is off already behaves correctly; only one whose default is on is
    # wrong, and turning any of these on needs a source for the value. The
    # uvarInfo table was such a source and its 27 have been taken; for the rest
    # there is no statement of the default anywhere in the tree, and a number
    # invented here would be a behaviour change wearing the clothes of a fix.
    #
    # Two things read as off wrongly and neither is reachable: the CVars for
    # movie recording and for voice chat, both features this client does not
    # have. MacOptionsFrame was shown and updated to check the first of those -
    # it draws without raising, so the arithmetic worry there is not real.
    #
    # Seven, and the number written here had been left where it was introduced
    # while the list shrank underneath it. The whole list today is
    # MovieRecordingCompression, Framerate, GUI, Icon, Quality and Width - the
    # six above - plus lfgDebug. A ceiling of 41 against a measured 7 is not a
    # bar: it would have let 34 new unanswered CVars through without saying so.
    #
    # Re-pinned against the loader rather than guessed from it. Reading the
    # interface through loaded_files() named 81 CVars instead of 77 and left the
    # misses exactly these seven, which is worth recording because the other
    # numbers on that tool all moved.
    ("declared_vs_read_check.py",
     r"CVars named, (\d+) the client never answers", 7,
     "CVars the client never answers, so they read as off"),
    # The half of that list that raises rather than reading as off. A CVar the
    # interface only tests survives answering nothing - the branch behind it
    # does not run. One fed to tonumber() and then to arithmetic does not:
    # watchframe.lua sets WATCHFRAME_FILTER_TYPE from
    # tonumber(GetCVar("trackerFilter")) on VARIABLES_LOADED and then calls
    # bit.band on it, so the quest tracker worked until the login event meant to
    # configure it and went down on its next update, every session. The world
    # map had the same shape in WorldMapFrame_SetOpacity.
    #
    # One left: MovieRecordingCompression, behind `if (not IsMacClient()) then
    # return` in macoptionsframe.lua, and IsMacClient answers false.
    ("declared_vs_read_check.py",
     r"^(\d+) CVar\(s\) with no default that the interface does arithmetic", 1,
     "CVars with no default that the interface does arithmetic on"),
    # Zero now, because the one that will never agree is named in the tool with
    # why instead of counted here. DEFAULT_CHAT_FRAME's bootstrap value is a
    # stand-in for before the interface loads and FrameXML replaces it on
    # purpose; what that cost is handled by the redirect in
    # AddonManager::loadFrameXml rather than by making the two agree. A count
    # of one could have hidden a second disagreement behind it.
    ("declared_vs_read_check.py",
     r"^(\d+) constant\(s\) set in both places", 0,
     "constants the bootstrap and the interface disagree about"),
    # Both arms are zero, and what used to hold them up is now named in the
    # tool with the reason rather than counted here - a count of one or four
    # cannot tell a decision from a new fault arriving as an old one leaves.
    ("framexml_event_arity.py",
     r"^(\d+) fired with fewer arguments than a handler reads", 0,
     "events fired with fewer arguments than a handler reads"),
    ("framexml_event_arity.py",
     r"^(\d+) fired from several places with differing counts", 0,
     "events whose argument count depends on which path fired them"),
    # Three, and every one is unreachable: the event that shows its dialog is
    # not fired anywhere under src/. LEVEL_GRANT_PROPOSED is Recruit-a-Friend
    # level granting, and TRADE_REPLACE_ENCHANT is the trade-window twin of
    # REPLACE_ENCHANT - which *is* fired, from inventory_handler, and whose
    # verb is bound. END_REFUND and END_BOUND_TRADEABLE left the list when the
    # enchant path began raising them and their verbs were bound.
    #
    # It was twenty-five. The rest went as the bind-confirmation family and the
    # socketing prompts were implemented, and the ceiling stayed at twenty-five
    # until 2026-08-05, permitting twenty silent regressions.
    #
    # The ceiling is for the day one of those four events starts being fired: a
    # popup that opens with an unbound accept is a player pressing a button and
    # getting an error. That day came for CONFIRM_LOOT_ROLL, and in the useful
    # direction - it is raised by the *client*, not the server, so nothing here
    # raised it and Need on a bind-on-pickup item bound it with no warning.
    # Checking whether a popup is reachable means asking which event shows it
    # and whether this client fires that event, not whether the verb is bound.
    ("staticpopup_verbs_check.py",
     r"^(\d+) name\(s\) a popup button calls and nothing answers", 0,
     "names a static popup's buttons call that nothing answers"),
    # The three wire-shape checks. Each is a fault that no test catches: a
    # request the server drops on the floor, a reply read at the wrong offsets,
    # a guard that stops a handler running at all.
    ("cmsg_size_check.py",
     r"^(\d+) request\(s\) shorter than the server reads", 0,
     "requests shorter than the server reads, which it drops"),
    ("cmsg_size_check.py",
     r"^(\d+) request\(s\) written in a different shape", 0,
     "requests written in a different field order from the server's"),
    ("packet_layout_check.py",
     r"^(\d+) packet\(s\) read in a different shape", 0,
     "replies read at different offsets from the ones written"),
    ("packet_size_check.py",
     r"^(\d+) guard\(s\) longer than the packet", 0,
     "guards longer than the packet, so the handler never runs"),
    # Six, and five of them are right: scripts and registered events live on
    # the Lua table and always will, and GetName reads a name set once at
    # creation. The ceiling is for the seventh. SetParent sat in this list
    # writing __parent while layout went on using the widget's, and GetCenter
    # read a field that only a dead SetPoint had ever written.
    ("widget_field_check.py",
     r"^(\d+) method\(s\) touch only a Lua field", 0,
     "frame methods writing a Lua field where the widget is what is read"),
    # Nineteen, none of them reachable: the login splash, the tic-tac-toe
    # minigame, and one talent-frame background behind a branch that cannot run
    # - SELECTEDSPEC_DISPLAYTYPE is "GOLD_INSIDE" and the texture is only asked
    # for by the two "PUSHED_OUT" spellings. The ceiling is for the twentieth. A
    # missing texture raises nothing: the frame is built, laid out and drawn,
    # and the part that should have art is simply absent.
    ("framexml_art_check.py",
     r"^(\d+) not in this install", 1,
     "art the interface asks for that this install does not have"),
    # What a CVar change is announced as is SetCVar's third argument, and the
    # interface's settings tables carry that pair (`cvar = "buffDurations",
    # event = "SHOW_BUFF_DURATION_TEXT"`). A change made in this client's own
    # settings window has no panel to supply it, so it announces from kNamed -
    # and every row here was a setting whose CVar moved while the frames waiting
    # for the announcement sat, because the transform answered BUFF_DURATIONS and
    # the listeners compare SHOW_BUFF_DURATION_TEXT.
    ("framexml_cvar_label_check.py",
     r"^(\d+) pair\(s\) this client would announce as something else", 0,
     "CVAR_UPDATE announcements disagreeing with what the interface declares"),
    # A label compared in the interface and passed by nobody is a dead branch
    # there too, so it is only a gap where this client cannot reach it either:
    # a setting this window drives whose frame never hears about it.
    ("framexml_cvar_label_check.py",
     r"(\d+) of them unreachable here as well", 0,
     "CVAR_UPDATE labels the interface compares that this client cannot announce"),
    # The same question the event-arity sweeps ask, one layer down: an inline
    # <OnX> body is a function whose parameter list the emitter decides from
    # the script's name, and a body naming something that list does not carry
    # reads a global, finds nothing and carries on with nil. Two remain and
    # both are Blizzard's own deliberate nil, guarded on the far side.
    ("framexml_script_args.py",
     r"^(\d+) body/signature disagreement", 0,
     "handler bodies reading an argument their signature does not carry"),
    # A dozen things are driven by finding a FrameXML frame by name and
    # handing it something - the minimap and world map are told where to be,
    # every portrait and model frame is handed an image rendered for it. A name
    # matching nothing answers null: no error, no warning, no picture, and a
    # typo looks exactly like a frame that was never built. Zero, because there
    # is no reason to look up a name the interface does not have.
    ("framexml_lookup_names_check.py",
     r"^(\d+) looked up that the interface does not declare", 0,
     "frames this client looks up by a name the interface does not declare"),
    # Unit bindings that never look at the unit they were asked about and
    # answer from the player. A number belonging to the wrong character is the
    # hardest kind of wrong to see - nothing empty, nothing zero, nothing
    # raised. UnitStat, UnitResistance, UnitArmor, UnitAttackPower, UnitDamage
    # and UnitFactionGroup all sat here, listing a hunter's own figures as the
    # pet's and putting an Alliance badge over a Horde target;
    # SetInventoryItem did the same on the inspect paperdoll.
    #
    # Seven, each read once. Five are the player's sheet alone, the pet tab
    # having no ranged or defence line - UnitDefense, UnitRangedAttack,
    # UnitRangedAttackPower, UnitRangedDamage, UnitAttackBothHands. The other
    # two are the check's own blind spots, named in its docstring: IsUnitOnQuest
    # takes the unit second, and UnitPlayerOrPetInRaid delegates to a binding
    # that does resolve.
    #
    # UnitControllingVehicle left when the *named* bodies were brace-matched as
    # well as the inline ones - a one-line function has no closing brace at the
    # start of a line, so the non-greedy form ran on and gave it the next
    # function's calls.
    #
    # Was ten, and the two that left were never really here. The inline-lambda
    # body was found by looking for a closing "}}" at a fixed indent, which only
    # a multi-line lambda has, so a one-line one was invisible and a multi-line
    # one's body ran on to the next "}}" it could find - swallowing whatever lay
    # between and inheriting its gh->getX() calls. GetUnitHealthModifier,
    # UnitIsSameServer and SetAchievementComparisonUnit were reported for code
    # that was not theirs, and which bindings appeared depended on how the ones
    # above them happened to be formatted: reformatting GetStatistic changed the
    # count. Braces are matched now, and the one-line form was seen to be caught
    # before this number was trusted.
    ("unit_argument_check.py",
     r"^(\d+) unit binding\(s\) that never look at their unit", 0,
     "unit bindings answering from the player whatever they were asked"),
    # Requests the server reads off the wire and throws away - an opcode
    # registered Handle_NULL. Two, and both are accounted for:
    # CMSG_SUSPEND_COMMS_ACK is an acknowledgement the server has no use for,
    # and CMSG_PET_UNLEARN_TALENTS has no live opcode to replace it - a pet
    # talent wipe is a spell, the way the player's spec switch turned out to
    # be. A third row means a request that leaves and changes nothing, which
    # is the quietest failure a request has: nothing malformed, nothing
    # logged, no size or layout check disturbed. The difficulty change and the
    # ready-check answer both sat here.
    ("discarded_request_check.py",
     r"^(\d+) that the server reads and discards", 2,
     "requests the server reads and discards"),
    # The same table read backwards: a message the server sends that this
    # client names and never handles. Judged by whether the server *builds* one
    # anywhere outside its own opcode table - a name kept only for recognition
    # is not a gap, and one in a WorldPacket constructor is a packet arriving
    # here and being dropped. Three were live on 2026-08-06: the hover,
    # feather-fall and water-walk broadcasts, missing from the relay list their
    # siblings were already in. Zero, and taking one back out reports it. 4s.
    ("discarded_request_check.py",
     r"^(\d+) that the server actually builds", 0,
     "server messages this client is sent and never handles"),
    # Update-field indices against the server's own UpdateFields.h. Zero, and it
    # has to stay zero: a wrong index reads whatever sits at that slot and the
    # value is simply wrong forever, with no error anywhere. Five were wrong
    # when this was written - UNIT_FIELD_BYTES_1 and UNIT_DYNAMIC_FLAGS at 137
    # and 147, which are inside the unit block and so look right, against the
    # server's 74 and 79; and the chosen title and both PvP currencies past
    # PLAYER_END, where nothing can arrive. WotLK only: it is the only server
    # here, and the other expansions' files are unverifiable from it.
    ("update_field_check.py",
     r"^(\d+) disagree with the server's own header", 0,
     "update-field indices disagreeing with the server's header"),
    # DBC field indices naming a column the file does not have. One:
    # CharacterFacialHairStyles.Geoset200 = 8. The layouts describe the stock
    # nine-column file, which is a real shape and the right thing for them to
    # describe; the eight-column file both installs here carry is handled by
    # detectFacialHairFields, which picks 3-5 on the field count. Lower this
    # only by making that decision somewhere the JSON can express, and read a
    # new row as a column being read from padding - that one was drawing no
    # facial hair at all and saying nothing.
    #
    # One rather than four because the check now scores the four layouts
    # against the files and reads only the best-fitting one. There is a single
    # set of DBCs here; checking a Classic layout against WotLK data reported
    # three expansions' worth of noise that looked exactly like findings.
    ("dbc_layout_check.py",
     r"^(\d+) field\(s\) naming a column the file does not have", 0,
     "DBC field indices naming a column the file does not have"),
    # The same layouts naming a column that exists and answers no string in any
    # record - the in-range half of the problem, which the line above cannot see
    # at all. One row, read and kept: Spell.SpellFamilyName = 208 is not a string
    # in 3.3.5 but the spell's family *id*, a small integer, and only became a
    # localised name in a later expansion. The name ends in "Name" and the column
    # does not hold one, which is the mistake this section can make; it is pinned
    # rather than filtered out, because the filter would be as much of a guess as
    # the name was and a second such row is worth reading.
    #
    # Twenty-two other rows went the first time this was written, all of them the
    # same false alarm: DBCFile::promoteLocalizedStrings copies a non-enUS file's
    # text back to each localised block's first column before anything reads it,
    # so CharTitles.Title = 2 and Spell.Name = 136 read correctly out of columns
    # that are zero in the file. That rule is ported into the sweep, which is
    # what makes this line worth having: the two columns it does not explain are
    # findings. That is also how the male/female split in CharTitles.dbc turned
    # up - and reading only the male column named every female player by the male
    # form of her title, which in German is a different word.
    ("dbc_layout_check.py",
     r"^(\d+) field\(s\) naming a column the file does have, which answers no "
     "string at all", 1,
     "DBC field indices naming an in-range column that answers no string"),
    # Packet handlers that change this client's own model, tell the player in
    # chat, and tell the interface nothing - the shape that produces a bug
    # correct after a relog and wrong until then. Twenty, each read once: what
    # they write is bookkeeping nothing draws.
    #
    # The count rose from fourteen when the sweep learned to read named handler
    # methods as well as inline lambdas - a dispatch entry is often one line
    # calling handleFoo, and reading only the lambda sees a body that calls one
    # function. Four real ones have been fixed: the equipment manager's new
    # set, the withdrawn summon dialog, a dead pet's frame and ability bar, and
    # the flight map left open for the whole flight.
    ("handler_announce_check.py",
     r"^(\d+) that tell the player and not the interface", 0,
     "handlers that change state and announce nothing"),
    # Packet fields the parser fills in that no line outside the parser reads.
    # The mirror of handler_announce_check: that one asks what a handler fails
    # to pass on, this asks what the wire carried that nothing collected.
    #
    # Three, all in the charter-purchase path: the signature counts and type on
    # the charters a vendor lists, which that list does not display - the
    # petition being signed reads its own requirement from a different struct.
    #
    # It was four. AuctionMailInvoice::ownerGuidLow came out when the auction
    # mail invoice was wired to FrameXML: parseAuctionMailBody had been
    # decoding those bodies all along and only this client's own mail window
    # read them, so handing mail over left the breakdown behind and a sale
    # arrived as a letter with the raw colon-separated body in it. A field
    # nobody reads usually means a branch nobody runs.
    #
    # Two of them were live the day it was written - a loot row the player
    # cannot take drawing as ordinary loot, and a group invite the server had
    # already refused raising the accept popup. Both sat next to a comment
    # saying the data was unavailable, which is the shape this exists to catch.
    # The rest of the set are fields checked once and found correctly unread,
    # each with its reason on its own line in the tool.
    #
    # Zero as of 2026-10-30. The last three were a melee swing's per-entry
    # integer damage and the count that sizes its run - neither reaches a log
    # line in either client, since the amount shown is the total ahead of the
    # run and the only per-entry sums are the absorb and resist arrays, capped
    # at two entries - and an auction mail's lot id, which names an item
    # instance the mail list never describes.
    #
    # The tool carries its own canary, because two separate mistakes make it
    # report a clean zero while seeing nothing at all.
    ("parsed_never_read_check.py",
     r"^(\d+) parsed and never read", 0,
     "packet fields stored by the parser and read by nobody"),
    # The mirror of the row above: a field every reader agrees on and no writer
    # ever fills, so they all agree on the declaration's initialiser. Zero,
    # because the one that was found - a charter's signature requirement,
    # permanently nine - is fixed and nothing should replace it.
    #
    # Three exceptions are named in the tool rather than counted here, all of
    # them written somewhere a member assignment does not appear: a reference
    # out-parameter, and a whole-struct assignment. The tool carries a canary,
    # because two of its three write-forms were added only after an empty
    # report turned out to be an empty *sweep*.
    ("read_never_written_check.py",
     r"^(\d+) read and never written", 0,
     "struct fields with readers and no writer"),
    # Frames the interface declares that the emitter does not create. Runs the
    # real emitter over each file and looks for the name in what came out,
    # which is the one question about it that reading either side cannot
    # settle.
    #
    # Zero across 162 files and 2298 frames. It matters because a dropped frame
    # raises nothing: the handlers that touch it die on a nil index somewhere
    # else entirely, and what the player sees is a panel that is present and
    # does nothing - the shape of several reports this week.
    #
    # Those two counts used to read 172 and 2369, because the file list was
    # `iface.rglob("*.xml")` with gluexml cut out by name. Cutting gluexml was the
    # right idea reached the wrong way: the walk also covered lcdxml's two layout
    # files, the seven FrameXML files no Include reaches (bindings, focusframe,
    # minigameframe, opacitysliderframe, petpopup, questtimerframe, tictactoeframe)
    # and one addon frame's manifest-less file. 71 named frames in those ten files
    # were being compared against the emitter - a dropped one there would have
    # been printed in the same list as a dropped frame the client really asks for,
    # which is how a real finding gets lost among findings nobody can act on. The
    # loader's chain answers the question instead of a path pattern, and the
    # verdict is unchanged at zero either way, which was measured rather than
    # assumed - a population shrinking by ten files is also what a blinded sweep
    # looks like.
    #
    # Needs the framexml_emit target; it says so and stops rather than
    # reporting a clean zero it did not earn.
    ("framexml_frame_emitted_check.py",
     r"^(\d+) file\(s\) with frames the emitter does not create", 0,
     "frames declared in XML that the emitter never creates"),
    # Top-level FrameXML frames named nowhere in framexml_takeover.cpp -
    # neither handed over nor suppressed.
    #
    # This comment used to say all forty-four had been checked against this
    # client's own UI and none had a counterpart. That was wrong, and wrong in
    # the way a claim written once and cited afterwards usually is: the check
    # it describes was a search for look-alike windows, and what makes a
    # duplicate is a shared *trigger*. Three of the forty-four were charter
    # windows raised by three events this client fires, beside two popups
    # social_panel.cpp draws from the same packets. They are
    # UiElement::Petition now.
    #
    # Fifty-seven, where the read list was thirty-eight, because the check could
    # not see windows declared in the interface's addon files: it globbed
    # FrameXML's folder, and the half that looked for addons looked at a
    # repository path rather than at the interface being checked. The nineteen
    # that arrived are all of them, and none has been adjudicated yet -
    # ArenaEnemyFrames, AuctionDressUpFrame, AuctionProgressFrame,
    # BackpackTokenFrame, BarberShopBannerFrame, BattlefieldMinimap,
    # BattlefieldMinimapTab, CalendarFrame, EventTraceFrame, GMChatFrame,
    # GMChatStatusFrame, GMSurveyFrame, GuildBankPopupFrame, ItemSocketingFrame,
    # KeyBindingFrame, MacroFrame, MacroPopupFrame, StopwatchFrame,
    # TimeManagerFrame.
    #
    # Each is one of two questions, and they are opposite answers: this client
    # draws that window itself, in which case FrameXML's copy has to be
    # suppressed or the player sees two; or it does not, and the window is
    # FrameXML's to draw. Do not lower this ceiling to make it green; answering
    # the question for one of them is what lowers it.
    #
    # Naming a frame in the takeover file settles the first of those and nothing
    # else. What decides whether such a window's calls answer at all is the
    # missing-API fallback in lua_engine.cpp: every unknown PascalCase global
    # answers a no-op object, except the ones in `__WoweeLoadOnDemandFrames`,
    # which answer nil so FrameXML's `if ( not MacroFrame ) then
    # MacroFrame_LoadUI() end` asks for the addon instead of reading "already
    # loaded". Six of these are in that list today - ArenaEnemyFrames,
    # BattlefieldMinimap, BattlefieldMinimapTab, KeyBindingFrame, MacroFrame,
    # TimeManagerFrame - and the tool now says which, next to the name.
    #
    # The list carries that evidence because a list of 57 bare names is a list
    # nobody reads: each line names the strongest thing this checkout already
    # knows about the window, out of four. The load-on-demand list; the frame
    # name in the C++ that feeds it ("hides OpenMailFrame when not"); the
    # window's own routine (`ItemSocketingFrame_LoadUI` in lua_socket_api.cpp);
    # or its base name's routine, which is the weak one and is labelled weak -
    # `ChatFrame_` credits ChatFrame7 without any line being about ChatFrame7.
    # Measured on this tree: 6 / 6 / 18 / 27. The 27 named nowhere are the work.
    # The count itself did not move, so the 57 is still the bar; what moved is
    # whether the list can be read. Canary on the evidence, in memory: ask for
    # OpenMailFrame, GroupLootFrame1, ItemSocketingFrame and a name invented for
    # the test, and the three real ones get three different tiers while the
    # invented one gets "nothing in this client's code mentions it".
    #
    # The row is graded against the count the tool now prints, which it did not
    # use to print - the list came out with no number on it. The check also had
    # no argument of its own, so on a machine without the interface in the
    # repository it read nothing and printed "0 top-level windows" plus every
    # suppressed name as one "no XML declares", exit 0; it now stops and says so,
    # and the source names `Data/interface` in one piece so the guard can see
    # that this is one of the sweeps that needs an installed interface. Its
    # second half had the same fault in miniature: with no XML the inherits
    # check printed "0 templates and font objects inherited; 0 declared.
    # Every inherits= resolves." - a clean verdict from a run that had opened no
    # file, on the command line that had just been told nothing was read.
    ("framexml_window_check.py",
     r"^(\d+) neither owned nor suppressed", 57,
     "top-level windows no one has decided draws them"),
    #
    # So the ceiling guards a list that has been read the right way once, on
    # 2026-08-05, with the result written into the tool's docstring: fifteen
    # dormant, eighteen opened by a control in FrameXML's own interface, four
    # waiting on an event nothing fires. The thirty-eighth is the one to look
    # at. The tool's own blind spot is frames built by CreateFrame, which its
    # docstring measures and lists.
    # Bindings answering a boolean or nil where FrameXML compares a number.
    # Never in this list until 2026-08-05, which is the whole reason its nil
    # arm could be added and be hollow at the same time: nothing ran it.
    # Two standing rows, both read and both written into its docstring -
    # an unreachable debug reader and a Wintergrasp timer whose nil is
    # `and`-guarded.
    # A global FrameXML calls that exists here only as a widget method. The
    # unbound-global sweep cannot see this by construction - methods and
    # globals register the same way, so a method makes the global read as
    # answered while it stays nil. GetText was that for months, raising every
    # time the reputation list opened. Zero is the only acceptable number and
    # the tool carries three canaries so a zero means something.
    # A texture the shadow passes' sets are written with once, let go of at a
    # map change (T9, 2026-11-24).
    ("fallback_texture_check.py",
     r"^(\d+) of them let go of while the set is kept", 0,
     "textures a descriptor set outlives"),
    # This client's own slash commands, and whether FrameXML's chat can reach
    # them. Zero with the bridge in addon_manager, seventy-one without - so the
    # number answers the real question rather than standing in for it, and
    # deleting the bridge is what makes it fail. Verified that way. Verbs this
    # client's own windows can reach and FrameXML cannot. The question that found
    # the slash-command registry, so it is worth running rather than remembering -
    # 2.7s. Thirty-three, down from sixty-six as the windows that reached them
    # were handed over, and all triaged in the tool: callback wiring, the glue
    # screen, the 3D world, five with a bound FrameXML equivalent, and window
    # state FrameXML replaces whole. Thirty- four since 2026-09-20:
    # getUpdateCheck, which the login screen reads to say a newer release exists.
    # FrameXML has no equivalent because the release it is talking about is this
    # client, not the game. Thirty-five since 2026-09-22: setAutoFaceTarget, the
    # Combat page's debug setting pushed to the game each frame beside setAutoLoot
    # and setAutoRepair - a client setting, not a capability FrameXML is missing.
    # Thirty-six since 2026-10-09: turnOrCancelGroundTargeting, a right click on
    # the 3D world while a spell waits for a place (WorldFrame's own input, beside
    # aimGroundTarget); FrameXML's SpellStopTargeting still reaches
    # cancelGroundTargeting. Thirty-seven since 2026-10-10:
    # factionReactionToPlayer, which is a question rather than a verb - how a game
    # object's faction regards the player, for the pointer over it. UnitReaction
    # answers it for units; FrameXML has nothing that asks it of a game object.
    # Forty since 2026-11-16: the world frame's own input - click to move
    # (clickToMoveTo and its kin, clickDeadUnit), the world pick (worldPickFlags,
    # worldPickTakes) and the cursor-off pick of the object ahead
    # (softInteractTarget, npcServiceOffered). The client answers these in
    # WorldFrame's input handler, which FrameXML does not reach either. Forty-two
    # since 2026-11-24: gossipPoint and dropGossipPoint, the place a guard's
    # gossip marks, which the minimap draws and lets go of where it is reached
    # (client code). The forty-third is the one to look at.
    ("framexml_unreachable_verbs.py",
     r"^(\d+) verbs this client's own windows can reach", 42,
     "verbs only this client's own windows could reach"),
    # Emote tokens FrameXML can hand DoEmote that it cannot answer. One,
    # named "unused", which is a placeholder in FrameXML's own list. It was
    # two hundred and twenty-one until 2026-08-05, when DoEmote stopped
    # answering from a map written by hand and started reading EmotesText.dbc
    # through EmoteRegistry - the same table this client's own chat had been
    # reading directly all along, which is why nobody noticed until chat was
    # handed over and DoEmote became the only route.
    # Chat types FrameXML can hand SendChatMessage that it does not map. One,
    # REPLY, and it is correct: processChatType rewrites /r to WHISPER before
    # anything is sent, so it cannot arrive. The binding mapped eight of
    # thirteen until 2026-08-05 and *defaulted to SAY*, so every numbered
    # channel line, every raid warning and every custom emote was said out
    # loud to whoever was standing nearby. It refuses an unknown type now.
    # Sweeps that cannot run at all. Not their numbers - this runs the ones
    # sweep_guard does not, and reports any that raise or exit non-zero.
    #
    # Two broke on 2026-08-05 from a single edit: the candidates tier lost its
    # `for (const char* name : {...})` loop and two tools parsed that loop and
    # called .group(1) on the None they got. handover_halves_check is in this
    # list, so ctest caught it in under a minute; framexml_live_stubs is not,
    # and it sat crashing until someone happened to run it. 18s.
    # Bindings that answer something plausible and do nothing, reachable from
    # an element FrameXML draws. Thirty-nine, and almost all are systems that
    # are genuinely absent - voice, Battle.net, movie recording, the debug zone
    # map, arena opponents, WotLK's non-existent skill points. Two were read
    # properly on 2026-08-05 and left: GetBattlefieldInstanceRunTime, whose
    # value is in no packet this client is sent, and the container sell-cursor
    # pair, which is cosmetic.
    #
    # The ceiling is for the next one. A stub added on a handed-over element is
    # the shape DoEmote had - plausible, silent, and invisible until the panel
    # that needs it is the only route. 8s.
    #
    # A hundred and ninety-five now, and the jump is this sweep learning to see
    # a stub written out in place. It recognised only the named shared ones -
    # lua_ReturnNil and its family - so a lambda answering a literal in the
    # table counted as an implementation. Which is what a stub is: the test is
    # now that stripping the pushes and the return leaves nothing that calls
    # anything, arrived at after asking the question the other way round marked
    # GetActionBarPage, GetSelectedFaction and GetSelectedSkill, all three of
    # which do consult something - a Lua global, a C++ static - just not the
    # game handler.
    #
    # Down to sixty-three on 2026-10-31, and the drop is the sweep's own reach
    # narrowing rather than sixty-five stubs being answered: what it calls a
    # stub now is a body that reduces to pushes, which counts GetMultiCastBar-
    # Offset (six, because the client's binding is a bare literal) and leaves
    # the BN family, the voice family and the debug zone map listed as they
    # were. Two names did leave for good: debugstack and debuglocals, which
    # answer their frames and values from C now instead of a Lua stub.
    #
    # Read that list before raising this number again. Rows like
    # GetMultiCastBarOffset and IsMacClient are already the client's answer;
    # what they ask is for a body that happens to be trivial, not for work.
    #
    # The thirty-nine above were each read. The hundred and fifty-six that
    # joined them have not been, and saying so is the point of writing it here.
    #
    # The two names this entry used to hold up as the real work in the list are
    # gone from the report, which is why they are written out here one last
    # time rather than left to be re-found. GetQuestLogCompletionText reads the
    # fifth string of SMSG_QUEST_QUERY_RESPONSE - the quest log entry does carry
    # it, and the walk that skipped it is what made this look unanswerable -
    # and falls back to the quest's own objectives sentence, because the tracker
    # and the world map pin draw this line whether or not it is empty.
    # GetQuestLogRequiredMoney reads rewardMoney negated, the same reading
    # quest_rewards.hpp's questDialogMoney() applies: a money requirement is a
    # negative reward. Whether the core behind this actually sends one is a
    # server-side question, WOWEE_SERVER_SRC is unset here, and so that half is
    # unverified - it is not listed, which only means its body calls something.
    ("framexml_live_stubs.py",
     r"^\d+ bindings, \d+ of them stubs, (\d+) reached from a handed-over element", 63,
     "stubs reachable from an element FrameXML draws"),
    # Log lines whose only bound is a clock: guarded by a static timestamp and a
    # difference against it, which bounds the rate and not the total, so any
    # condition that *holds* writes the same sentence for as long as it holds.
    # Zero today, and the four this used to report are in the tool with their
    # reasons: two were fixed (the no-floor dump now fires once per yard square
    # under the player, the fog readout once per change in the three numbers it
    # prints), and two were the sweep reading a member-held previous value and a
    # counting-out retry counter as a bare clock.
    #
    # Ceiling 0 on purpose. A new row here is a new line that will not stop
    # printing while its condition holds, which is the bug class this exists for
    # - not a count allowed to drift.
    ("timed_log_check.py",
     r"^(\d+) log line\(s\) bounded by a clock and nothing else", 0,
     "log lines spaced by a clock and bounded by nothing else"),
    # FrameXML calls a name nobody defines. Four, and none of them is work.
    #
    # This sweep had no entry here and no encoding on its reads, so on a
    # Windows checkout it died in its first loop - `open()` over the addons'
    # C++ defaults to the console codepage, and the first 0x9d byte in a source
    # comment raised before it had looked at anything. It had been dead for
    # however long those comments have held that byte, and nothing noticed,
    # because a sweep that is not in this file cannot fail.
    #
    # The four: LOCAL_Function_Environment_Manager is FrameXML's own, and
    # MovieRecording_IsCodecSupported, MovieRecording_GetProgress and the whole
    # MovieRecording family are absent from the executable - the byte stem
    # "MovieRecording" does not occur in it at all.
    #
    # CalendarNewArenaTeamEvent is the interesting one and it is not missing.
    # The name occurs exactly once in the image, inside "Usage:
    # CalendarNewArenaTeamEvent(index)", and the only instruction carrying that
    # address is the raise at the top, which is the handler registered for
    # CalendarMassInviteArenaTeam: Blizzard's own copy-paste, a Usage line
    # naming a verb that does not exist. The calendar block of the binding table
    # has CalendarNewEvent, CalendarNewGuildEvent, CalendarNewGuildAnnouncement
    # and CalendarMassInviteArenaTeam, and no arena-event entry. WoWee carries
    # the same wrong Usage line for the same reason, so the two agree; what this
    # sweep reports here is a string in a binary, not an API.
    ("framexml_api_gap.py",
     r"^genuinely missing API\s*:\s*(\d+)$", 4,
     "names FrameXML calls that nothing in the tree or the bindings defines"),
    # The same question for methods reached through the widget metatable rather
    # than through _G. Four, and all four are dump.lua's writer object, which
    # nothing in the tree constructs - `/dump` has no way in.
    #
    # Eight until today: the sweep could not see a method installed by
    # assignment, so FrameXML's `self.Collapse = AchievementButton_Collapse`,
    # `self.Expand = AchievementButton_Expand`, `context.Write = DevTools_Write`
    # and `self.SetDisplayValue = self.SetValue` all read as raising. The rule
    # and what it deliberately leaves out are written out in the sweep's own
    # header; the one name there worth remembering is SetDisplayValue, which is
    # not API at all - the string does not occur in the client executable once, and the panels
    # that never assign it guard the call with `if (slider.SetDisplayValue)`.
    # Adding it to the engine would be inventing a method the client
    # never had.
    ("framexml_unbound_widget_methods.py",
     r"^(\d+) widget methods called that answer nil", 4,
     "frame:Method() calls that no binding and no FrameXML assignment answers"),
    # The _G half of the same question, one level further out: which globals
    # FrameXML calls that neither a binding nor its own tree defines. Seven, and
    # the sweep's own split says none of them is a raise waiting to happen -
    # zero are reached from a function that runs on its own, so every one needs
    # a player to open something first.
    #
    # CalendarNewArenaTeamEvent is the copy-paste Usage line the api_gap entry
    # above settled. Five are the MovieRecording family, and four of those five
    # are asked from macoptionsframe.xml and .lua - the Mac options frame, which
    # this loader never opens - in a client that has no movie recorder at all;
    # "MovieRecording" does not occur in the exe. The seventh,
    # VoiceChatButton_OnEvent, is a script handler on a voice chat button, and
    # the voice family is absent on purpose.
    #
    # Seven here against four there, and the two numbers are not comparable:
    # this sweep subtracts every name FrameXML defines itself, which retires
    # LOCAL_Function_Environment_Manager, and it counts a *handler attribute* as
    # a call, which admits VoiceChatButton_OnEvent.
    ("framexml_unbound_globals.py",
     r"^(\d+) called and nowhere defined", 7,
     "globals FrameXML calls that neither the bindings nor FrameXML itself defines"),
    # Text keys the C++ hands to the interface that have no line in it. One:
    # ERR_BATTLEGROUND_JOIN_XP_GAIN, from social_handler.cpp's arena-queue
    # refusal switch, case -9 - "cannot join as a group unless every party
    # member has the same XP gain setting". The interface kept its neighbours in
    # that family (JOIN_FAILED, JOIN_RANGE_INDEX, JOIN_TIMED_OUT) and dropped
    # this one along with the XP-gain setting it belonged to, and 3.3.5's
    # wording is GlobalStrings.dbc's, which is nowhere on these drives. So the
    # row's second argument - an English literal - is what even a German client
    # reads there, while its neighbours answer in the client's language.
    #
    # Nothing to fix and plenty to watch: a row added asking for a key the tree
    # *does* carry, and answered by its literal anyway, is the bug this reads.
    ("interface_text_keys.py",
     r"^(\d+) asks the interface has no line for", 1,
     "text keys the C++ asks the interface for that it has no line for"),
    # The one shape of a missing name that raises instead of coming up empty: a
    # numeric `for` whose limit is nil ("'for' limit must be a number"), which
    # takes the handler around the loop down with it. GetNumTrackingTypes was
    # unbound that way, and the minimap's tracking menu went dead rather than
    # blank - a button that does nothing and no error on screen.
    #
    # Pinning this was refused once, on the record, because the sweep "cannot
    # fail": a fault written into a loaded interface file stayed clean. That was
    # the tool reading half the tree. Its own globs - `*.lua` and
    # `addons/*/*.lua` below whatever path was named - read the addons and never
    # the core when pointed at the interface, and the core and never the addons
    # when pointed at FrameXML: 52 files one way, 135 the other, against the 181
    # the loader opens. The fault stayed invisible because the file it sat in
    # was on the closed half. It asks the loader which files it opens now, and
    # the same test - `local count = GetNumWoweeCanaryThings()` with a loop over
    # it, plus the direct form - goes 0 -> 2 appended to actionbutton.lua, both
    # forms reported, the file restored byte for byte afterwards. A zero is
    # pinnable when the sweep can fail; that is the whole test of one.
    #
    # Zero today. The 49 `for i = 1, select(" ", ...) do` sites in the loaded
    # files are excused by the interpreter's own name set rather than by the
    # interface mentioning `select` in restrictedenvironment.lua - which it does
    # (`select = select;`, a key of RESTRICTED_FUNCTIONS_SCOPE), and excusing
    # forty-nine loops on the strength of that one line is how this sweep was
    # clean before it was reading everything.
    ("framexml_for_limit_check.py",
     r"^(\d+) unprovided global\(s\) in a for-limit", 0,
     "a missing name used as a numeric for-limit, where nil raises"),
    # The quieter twin of that fault: a missing *CVar* is not a raise, it is a
    # branch never taken. An unknown name answers "0", UpdatePaperdollStats
    # compares against five category names, and the character sheet grew two
    # empty panels under the model with nothing anywhere saying why. 22 CVars in
    # the files the loader opens are compared against a literal and every one is
    # answered explicitly. Canaried the same afternoon its file list was fixed:
    # a dropdown compared against BYCLASS/BYNAME, written into
    # actionbutton.lua, goes 0 -> 1, and the file goes back byte for byte.
    #
    # Pinning it needed the same fix as the entry above, because it carried the
    # same bug: two globs below the named directory, so naming FrameXML read 135
    # of the 181 files the loader opens with every load-on-demand panel closed -
    # and a name-valued CVar is a settings-panel thing, and half the settings
    # panels are addons. Measured on this install, the wider scan changes no
    # count: 22 either way. A sweep reading half the tree reports zero twice as
    # confidently as it reports the truth.
    ("framexml_cvar_check.py",
     r"^(\d+) whose default \"0\" can never match", 0,
     "a CVar whose default can never match the literals FrameXML compares it against"),
    # Events the interface registers a handler for that this client never sends.
    # 510 registered, 164 silent - a backlog count rather than a bar, pinned so
    # that a name going quiet or a wire being added shows up as the number
    # moving rather than as someone re-reading two hundred lines.
    #
    # The line this sweep prints first - "0 of 164 have a handler already", a
    # packet parsed into a handler that never raises the event - is the one worth
    # holding at zero, and it is not pinned: a zero line earns a ceiling by being
    # canaried, and canarying this one means writing a packet handler into the C++
    # for a message that has no wire, which is a change to the client rather than
    # a scratch fault in a file this reads. Read that line by hand; the tool
    # counts it out for you either way.
    #
    # What sits outside the 164 is worth knowing before reading it. Two names the
    # report prints are adjudicated as a decision rather than a gap (the voice
    # pair, whose packet is read and dropped by a skip handler), and six calendar
    # names are counted as *sent* only because they reach the interface through a
    # list of signal structs - a scan that looks for a name next to a fire call
    # would put all six in this number and read the rise as six regressions.
    ("framexml_event_gap.py",
     r"^never sent\s*:\s*(\d+)", 164,
     "events FrameXML registers a handler for that this client never sends"),
    # Third-party addons - the case every other interface sweep here is blind to,
    # because they are not in any manifest and not in FrameXML's tree. An
    # undefined global in one of them does not error: the fallback answers nil,
    # so the addon quietly stops doing the thing, which reads as a feature that
    # is present and broken rather than one nobody wired up.
    #
    # 23 bundled addons, one name between them: CalendarNewArenaTeamEvent, which
    # framexml_unbound_globals also finds and both read the same way - a header's
    # own Usage line copied into the file, not a call. Not pinned at zero: the
    # ceiling is drift for a *new* addon or a new gap, and the one row that is
    # there today is a judgement about a comment, not a fault to clear.
    ("addon_api_audit.py",
     r"^(\d+) distinct still missing across", 1,
     "an installed addon calling a global nothing defines"),
    # Bindings that read fewer arguments than the interface passes. The only
    # sweep here that asks whether an answer used everything it was told -
    # every other one asks whether a name is answered, and these names all are.
    #
    # The guard runs it with no interface to read, so this entry is skipped in a
    # guard run and the ceiling only bites when the sweep is run on its own with
    # the installed interface named, as its own usage line says.
    #
    # Seven faults on 2026-08-05, four of which *acted* on the wrong thing:
    # dragging a pet spell put a player spell on the bar, clicking a pet talent
    # spent a point in the player's tree, cancelling an aura by name raised
    # instead of cancelling, and click-casting on a unit frame cast on the
    # current target. None raised, and the icons were right in every one.
    #
    # Fifty-four, and the rise is the sweep seeing more rather than the client
    # doing worse: it matched only bindings written as named functions, so the
    # 738 registered as inline lambdas - more than half - were never asked the
    # question. Three faults came out of that half and are fixed; the twenty-two
    # rows it added are otherwise trailing optional flags of the kind already
    # here (exactMatch on StartDuel, FollowUnit, PromoteToLeader; showError on
    # CanInspect; includeAll on GetCategoryNumAchievements).
    #
    # Mostly genuinely optional arguments - the self-cast flag on UseAction and
    # its siblings, the show-realm flag on GetUnitName, the notify flag on
    # SetCVar - and three that are wrong and named here:
    # GetAttackPowerForStat needs a per-class coefficient table this client does
    # not have; StartAuction's numStacks would need a several-item request where
    # the builder writes one; DoEmote's target is a player *name*, and there is
    # no name-to-guid lookup here to resolve it with, so it emotes at the
    # current target. Each is wrong either way, and a guess would be harder to
    # notice than the gap. 4s.
    # Fifty-five, and the move from fifty-four is composition rather than
    # decay: the named-function bodies are brace-matched now, like the inline
    # ones, instead of running to the first "\n}" - which a one-line function
    # does not have, so it took the next function's body with it. Two rows were
    # never really there (SetOverrideBindingClick, ShowContainerSellCursor) and
    # three had been hidden behind swallowed text.
    #
    # Of those three: UnitBuff and UnitDebuff ignore a filter that is only ever "RAID", and
    # only when showCastableBuffs is on - which has no default and so reads false. Answering
    # it means knowing which buffs the player could cast or dispel, which this client has no
    # model of, so the list would be wrong in a different way. GetContainerItemPurchaseInfo
    # ignores the isEquipped flag and would look an equipped item up in a bag, which costs
    # nothing while the refund window it reports is untracked either way. Fifty-seven:
    # PromoteToAssistant and DemoteAssistant joined when they stopped being no-ops, and both
    # ignore the same trailing exactMatch flag PromoteToLeader beside them does. They match
    # exactly, which is the behaviour that flag asks for and the only value the unit popup
    # passes. Forty-eight: AddQuestWatch takes its duration now. The client keeps an expiry
    # beside the watch list and the client drops a watch once it is in the past, which is
    # what AUTO_QUEST_PROGRESS means: QuestLog_OnEvent re-watches a quest whose objectives
    # moved with MAX_QUEST_WATCH_TIME, so the tracker lets go of it five minutes later
    # without being asked. Forty-seven: UseAction's mouse button as well, which is only a
    # macro's -- but that is the click path to a macro icon, and clicking one had nothing
    # behind it while the hotkey for the same icon ran it.
    #
    # Thirty-eight, and the drop from forty-seven is the sweep losing two of its own blind
    # spots rather than nine rows being fixed. What the argument count accepts is a *reader*
    # of the argument, and it used to accept any lua_* call naming L beside a number:
    # `lua_pushboolean(L, 1)` is a value and `lua_pop(L, 2)` counts slots, so a binding
    # ending in a helper that pops two was credited with reading the mode it had dropped, and
    # a helper whose whole job is pushing two values made the binding that called it look
    # answered. And a helper had to be spelled static or inline to be asked at all, which hid
    # the shared reader the three item-use bindings take their target through - they were on
    # the list as ignoring it. Both directions of that error were live: three rows were never
    # there, and SetPortraitToTexture had been hidden by a push counted as a read.
    # GetAttackPowerForStat, the row this ceiling has always carried as known and unfixed,
    # left with the second fix too: its binding reads nothing at all, so "reads 1, passes 2"
    # was never its shape. It is listed under its own heading now, with the sixty-four other
    # bindings that answer a call while looking at none of it - a wider fault than the count
    # can grade, and one the ceiling does not track. Thirty-seven: UninviteUnit takes its
    # reason now. That argument was not free text the interface invented - the client reads
    # it, caps it to 64 characters with every pipe left out, and the client puts it into the
    # kick packet behind the guid, which is the send that client makes: opcode 0x76,
    # CMSG_GROUP_UNINVITE_GUID, guid then reason. WoWee kicks by name on 0x75, a verb that
    # binary's UninviteUnit never uses, and had no field to put a reason in. A name it can
    # resolve from its own group roster now goes on the client's packet with the reason
    # beside it; a name it cannot - a unit popup's "Bob-Icecrown", with SHOW_REALM_NAME on -
    # still goes on the name-addressed verb, which is what a typed /kick has to fall back to.
    # Thirty-five: the two trade skill dropdown filters read their second and third arguments
    # now. Both were modelled here as a single picked index, on the reasoning that the
    # installed panel's click handler always calls Set…Filter(id - 1, 1, 1) and nothing
    # unticks - and that reasoning is what the row was. The client has no pick to keep:
    # the two filters are masks that open and reset all-on, and the arguments say what to
    # do with one bit of them - zero clears that entry, one sets it and keeps the rest, a
    # third argument that is not zero sets it alone. What lives around that click handler
    # asks per entry: the panel works out which slot it is showing by walking the whole list
    # and asking each entry (TradeSkillFilterFrame_InvSlotName,
    # blizzard_tradeskillui.lua:546), which a single index cannot answer. Both Get…Filter
    # bindings now answer 1 or nil and the client do rather than a Lua boolean, and both
    # Set…Filter ones raise the client's own "Usage:" / "Bad sub class" / "Bad inv slot" /
    # "Missing on//off parameter" literals instead of storing whatever they were handed.
    #
    # What it does not close, said here rather than left to be rediscovered:
    # the client also remembers *which* sub-class was last touched
    #  and asks that row
    # which inventory slots it permits (the client reads the row's slot mask at
    # +0x10), so choosing a sub-class narrows and renumbers the second
    # dropdown.  Neither list here comes out of a table row - both are built
    # from the recipes this client already knows - so there is no row to ask,
    # and the two masks stay independent.
    # Thirty-four: GetAutoCompleteResults reads its fifth and sixth arguments
    # now. Its cursorPosition is a *character* offset, and the client clamps it
    # - absent, negative, or past the end all read as the end.  What the cursor
    # is for is not in the prefix test this client had: the client asks whether
    # the name begins with the text up to the cursor and then whether the text
    # *after* the cursor turns up again at or after the cursor inside the name,
    # stepping one character at a time for as many starts as the name has left.
    # That is the branch behind autoCompleteWhenEditingFromCenter (setter
    # of its own), registered with the default "1" and one of the names this
    # client registers and never acts on, so on is the only reachable branch -
    # and the plain prefix this client did every time is the CVar-off branch,
    # which a player would have to turn on to see.  The sixth argument decides
    # whether a name equal to the text counts at all: without it the exact name
    # is dropped (:8637), which is what chatframe.lua:4125 passes 1 to ask
    # "is this a real name", and here it was always kept.  The local player's
    # own name is no longer offered either: the client compares each name's
    # presence pair against the player's and the guid is the same
    # identity over the two lists that carry it.
    #
    # Three things around it stay, and the row does not say so: the fold here is ASCII while
    # the client folds accented letters as well; the second of those three CVars
    # (autoCompleteUseContext) switches the include and exclude masks off entirely when a
    # player turns it off, and that is not modelled - the masks are asked here whatever it
    # says; and the third (autoCompleteResortNamesOnRecency) reorders the list by who was
    # spoken to lately, which is state nothing here keeps. Thirty-two: the two talent-group
    # counts read their second argument now, and both answer a count they were told instead
    # of one they worked out. GetNumTalentGroups reads isInspect and isPet and answers the
    # inspected player's count for the inspected player, its own - the byte the talents packet
    # carried - for the player, and 1 for a pet only when the pet has a talent list that
    # itself reports groups. The player's count used to be inferred from whether the second
    # list had anything in it, which is wrong in the other direction: a second spec bought
    # and never spent is still a spec, and the panel draws a tab for it. Keeping that byte
    # (spell_handler's talentGroupCount_) also hands SetActiveTalentGroup the guard it was
    # missing - the client refuses an index at or past the count, so a character who never
    # bought the second spec no longer casts its spell - and its Usage literal.
    # GetActiveTalentGroup reads isPet too and answers 1, because a pet has one group; a
    # hunter's pet frame had been handed the player's own active spec and used that as the
    # pet's group.
    #
    # One row in that family stays and is now known to be right rather than unexamined:
    # LearnTalent. The client registers it as "Usage: LearnTalent(tabIndex, talentIndex[,
    # isPet])" and the client reads arguments 1, 2 and 3 and no further, so the panel's
    # fourth value has no reader in the binary either - the same shape as
    # JoinPermanentChannel's fourth, and said at the binding now.
    #
    # Twenty-eight: the groupIndex rows are the rest of that family, and they are closed. The
    # group lookup is ported as one helper - a number argument becomes a zero-based group,
    # and anything else, including no argument at all, is the group the player is standing
    # in; GetTalentPrereqs inlines the same three lines instead of calling it. An index out
    # of range is not clamped, because the group is a record index and a record that is not
    # there answers no points and no ranks: GetTalentTabInfo pushes 0 and 0, and
    # GetTalentInfo pushes the -1 and 0xffffffff it starts the pair at, each one pushed
    # one-based. GetTalentTabInfo reads it from argument 4, GetTalentInfo and
    # GetTalentPrereqs from 5 - Prereqs also reads argument 3 as isInspect now, which is what
    # picks the class whose layout the prerequisite positions come from, so inspecting
    # another class stopped drawing lines to the viewer's own tree. GetTalentLink takes the
    # same argument, and its rank from the same record; note that the client reads that slot
    # twice, at:6701 for the group and again at:6704 as the switch choosing between the
    # record's learned rank and its preview rank, although the Usage line puts isPreview in
    # the sixth slot - the panel names a group on every call, so a copied link carries the
    # preview figure, and it is read as the binary does rather than as the Usage line
    # suggests it meant. AddPreviewTalentPoints, GetGroupPreviewTalentPointsSpent and
    # ResetGroupPreviewTalentPoints take the same pair and refuse a group other than the one
    # the staging store belongs to: the client keeps a preview total per group, there is one
    # store here, and the panel only ever stages for the active spec
    # (blizzard_talentui.lua:443 gates the click on it).
    #
    # The inspect half needed the second list, and it is stored now:
    # SMSG_INSPECT_TALENT carries a talent list for every group the target has,
    # and the reader kept the active group's and threw the other away, so
    # InspectResult::talentRanks is talentRanksByGroup.  The total still counts
    # the active group alone, which is what stopped the double-counting in the
    # first place.  What stays unmodelled in that family, said at the bindings:
    # pet talents answer nil or zero as they did, and a preview staged for the
    # inactive spec is a state nothing here carries.
    #
    # Five more went with the group and inspect cluster: CanInspect's showError,
    # NewGMTicket's needResponse, and the third argument of GetPartyAssignment,
    # SetLootMethod and - through the same helper - SetPartyAssignment.  The
    # argument sweep counts reach, not correctness, so what that cluster also
    # fixed is not in this number at all: /maintank Bob, SetLootMethod("master",
    # "Bob") and GetPartyAssignment("MAINTANK", name, 1) all named nobody before,
    # because they resolved unit tokens only, and the four verbs' group and
    # leader gates, the taint gate ClearPartyAssignment should not ask (Set
    # asks it, Clear does not), and "no member named means the sender" were
    # wrong with every argument read.
    #
    # Six more went with the name-resolution cluster, and those six were the same argument:
    # TargetUnit, FollowUnit, StartDuel, PromoteToLeader, PromoteToAssistant and
    # DemoteAssistant all take exactMatch as their second argument, and every one of them
    # read one argument and stopped. Reading it is the small half of that cluster; the half
    # the count cannot see is that TargetUnit, FollowUnit and StartDuel resolved unit tokens
    # and nothing else, so a typed "/tar Felwolf" or "/duel Bob" named nobody at all, and
    # that FollowUnit had been matching the *target's* name by hand instead of taking the
    # resolver's answer - which needed a follow state that names a guid rather than "whatever
    # is targeted", since following the resolver's answer does not make it the target first.
    #
    # Three more went with the refund trio, and they were the same argument under a different
    # name: GetContainerItemPurchaseInfo, GetContainerItem- PurchaseItem and
    # ContainerRefundItemPurchase all take isEquipped, which turns their second argument from
    # a slot in a bag into a slot of the character pane, and none of the three read it.
    # Reading it is again the small half. What that trio was also doing wrong is not in this
    # number: the Info binding counted the *units* of what was paid and handed the figure to
    # a loop over entries, the item getter answered a fourth value the client pushes no
    # fourth of, and it treated the index as a slot in the record instead of an ordinal among
    # the entries that name an item; and the refund verb sent its packet whatever the state
    # of the world was, where the client refuses - with game error 0xc - unless the item
    # carries a purchase record and a merchant window is standing open. The three Usage lines
    # those bindings never raise are also not in the count; those are what the argument check
    # itself prints.
    #
    # One more went with the letter being written. ClickSendMailItemButton read one of the
    # two arguments mailframe.lua hands it, and the second is which button: the client reads
    # it with lua_toboolean, and the interface spells it `button == "RightButton"`. A right click
    # hands one row of the letter back and asks nothing of the cursor; a left click, or no
    # second argument, is the cursor's half. Those two had been swapped, because the binding
    # branched on whether the cursor held an item: right-clicking while carrying something
    # attached instead of taking anything back, and left-clicking a filled square emptied it
    # where the client picks that item up onto the cursor. The first argument went with the
    # branch: the row is an index into the client's own array, counted from zero, and -1
    # means "whichever row is free" - the client walks rows from zero when handed -1 and
    # otherwise writes just the row it was handed - while GetSendMailItem and its siblings
    # subtract one from theirs, so the two spellings are a row apart by design and the row
    # walk says which is the array's own. Reading a row number as a button number wrote one
    # row under the square that was clicked. The installed tree hands self:GetID and numbers
    # its buttons from one, which is newer FrameXML through a 30300 tag: 3.3.5's buttons can
    # only have handed the row number, since nothing on either side adjusts it. A row outside
    # the twelve and a letter already full are game error 0x248 over there and were a silent
    # no here.
    #
    # One more went with the spell book: CastSpell's third argument is the ALT-click, and the
    # client hands the cast routine the local player when that argument is true, instead of
    # the target it keeps.
    # spellbookframe.lua reaches that through IsModifiedClick("SELFCAST"), so an ALT-click in
    # the book asked for the target, target or no target, rather than for this player.
    #
    # What the rest of this count is made of, for whoever goes down the list. Two rows are
    # the installed interface asking about an argument the client never reads at all:
    # StartAuction's fifth, and LearnTalent's fourth. Three more are arguments a comma count
    # cannot see: CancelUnitBuff's filter changes place with the form it is used in, which is
    # written out at the binding, SetPortraitToTexture forwards its second with
    # lua_pushvalue, and CastPetAction takes its target through castPetSlot. GetUnitName is
    # the row that is not the client's binding at all.
    #
    # JoinPermanentChannel's pair is closed (e7d14943): the client's join worker the client
    # takes a by-client byte and a by-player byte, the interface's fourth argument is the
    # second of them, and the first is what gates the client's own
    # ERR_TOO_MANY_CHAT_CHANNELS. Both were being sent as zero.
    #
    # Two are closed as unimplementable rather than unfixed, and both were measured before
    # being set down. JoinBattlefield's third argument is the rated byte of
    # CMSG_BATTLEMASTER_JOIN_ARENA, and the client takes that branch off a
    # battleground-record table's record+0x24 == 4 test. Nothing on the wire writes that
    # table - SMSG_BATTLEFIELD_LIST's own reader the client consumes guid, from-where, type,
    # two level bytes, one flag byte, reward dwords and the instance list, with no type field
    # - so an arena queue needs a table before it needs a packet. GetCategoryNumAchievements'
    # second is not a hidden filter for an ordinary category: the client reads the hidden bit
    # (row +0x24 bit 0) only for the pseudo categories -1 and -2, and the argument instead
    # switches off a dedup keyed on row +0xc, which the catalog here has no equivalent of.
    # What the binding did get wrong is fixed: the client pushes two values, and it was
    # pushing three.
    #
    # What is left is GetBinding, GetBindingKey, GetBindingAction and SetBinding,
    # four rows for one absent concept: the mode this client's binding store has
    # no notion of.
    #
    # The printed line this pattern reads is worth spelling out: the sweep prints
    # every counted row and *then* says how many of them the client carries
    # no name for, and the two calibrations before the last recorded the second
    # figure rather than the first (17 where that message reported 18, 14 where
    # it reported 15) - one under, by however many rows are newer than this client,
    # which on this tree is the single GetUnitName row.  On a checkout with
    # Data/interface, where this sweep runs instead of being skipped, that reads
    # as over ceiling.  The printed figure is what is recorded below now: 12, the
    # count with the chat-join row above it closed.
    ("binding_arg_coverage_check.py",
     r"^(\d+) binding\(s\) read fewer arguments", 12,
     "bindings that ignore an argument the interface passes"),
    ("tools_run_check.py",
     r"^(\d+) that cannot run", 0,
     "sweeps that cannot run at all"),
    # A binding is registered two ways - as a named function, or as a lambda
    # written out in the table - and they are the same binding to Lua. Five
    # sweeps matched only the named form, so each asked its question of fewer
    # than half the bindings while reporting a number that read as all of them.
    # Fixing them on 2026-08-06 turned up a raising auction sell tab, a Create
    # All that made one item, a pet sent at the wrong target, three boolean
    # answers compared numerically, and a hundred and fifty-six uncounted
    # stubs. Zero, and one sweep was blinded again and seen to be caught before
    # that zero was believed.
    ("tools_run_check.py",
     r"^(\d+) that read only one of the two binding forms", 0,
     "sweeps that see under half the bindings they claim to check"),
    # A lazy loader that sets its "done" flag before checking the assets are
    # there disables itself for the session on one early call - no error, and
    # the panel is simply empty from then on. Zero, and the fault was put back
    # into ensureAchievementCategoriesLoaded and seen to trip it. Reported one
    # before it was taught to stop at the end of a function: a latch on the
    # last line of CharacterPreview::loadCreature was being read against the
    # opening guard of the next function down. 1s.
    ("lazy_load_latch_check.py",
     r"^(\d+) latch before checking that the assets exist", 0,
     "lazy loaders that latch before checking their assets are there"),
    # A frame named in the readiness tables that no file the loader reaches
    # declares. It reports NOT BUILT for ever, which reads as a fault in the
    # interface rather than in the list - and the list is where it is. Zero,
    # and a made-up name was put in and seen to trip it. 2s.
    ("framexml_promised_frames.py",
     r"^(\d+) promised by a table and declared nowhere", 0,
     "frames the readiness tables name that nothing declares"),
    # The mirror of the sweep above: not whether the answer used what it was
    # told, but whether it is spelled the way the caller looks it up. A token is
    # a table key, so a misspelling is a nil rather than a wrong value - the
    # rune bar's prefix came back nil from _G[""], and UnitRace's file name
    # asked for an asset with a space in it. Zero, and both faults were put back
    # and seen to trip it before that zero was believed. 1s.
    ("token_table_check.py",
     r"^(\d+) token\(s\) spelled so", 0,
     "token strings the interface cannot look up"),
    # Where the interface indexes a table with a binding's answer directly. A
    # reading list, not a verdict - the sweep can print the table's keys but not
    # what the binding answers. The one that put it here was
    # MAX_PLAYER_LEVEL_TABLE[GetAccountExpansionLevel()] against a table holding
    # 0, 1 and 2 while the binding counted from one: on Wrath it read nothing,
    # MAX_PLAYER_LEVEL became nil, and the comparison beside it raised on every
    # level gained.
    #
    # Eight, where the list had nine, because the sweep stopped globbing the
    # interface tree and asked the loader which files the client opens. The
    # dropped site is GlueBackgroundMusic[GetClientExpansionLevel()] in
    # gluexml/trialconvert.lua: gluexml is the login glue this client never
    # installs, and that file is the only place the table is written. A lookup no
    # interpreter here runs was occupying a slot whose whole point is "someone
    # should read this one".
    #
    # What did not move, measured rather than hoped: the key sets of the tables
    # the sweep compares tokens against are identical under both file lists -
    # CLASS_ICON_TCOORDS 10, RAID_CLASS_COLORS 10, PowerBarColor 16,
    # MirrorTimerColors 4, UnitLootMethod 5 - and the token verdict stayed 0. gluexml
    # does re-write CLASS_ICON_TCOORDS in charactercreate.lua, but adds no key the
    # loaded files do not already give. So this removed a phantom from a reading
    # list, not evidence from a verdict. Four of the eight call a binding this
    # client carries and all four have been read; a ninth means someone should
    # read that one. 1s.
    ("token_table_check.py",
     r"^(\d+) table lookup\(s\) keyed by a binding", 8,
     "tables the interface indexes with a binding's answer"),
    # A bound binding answering "" or 0 where the interface tests for nothing.
    # Only nil and false are false in Lua, so the branch meant for "there is
    # none" never runs and the one meant for "here it is" runs empty-handed:
    # GetAbandonQuestItems offered "you will lose:" with nothing after the
    # colon, and GetGuildBankTabCost kept the buy screen up for a guild that
    # owned every tab. Zero, and the first of those was put back in its original
    # shape and seen to trip it - the first draft could not, because it only
    # matched `if ( X() )` and both faults are written `local v = X()` and
    # tested on the next line. 2s.
    ("framexml_falsey_expected.py",
     r"^(\d+) answer something true where nothing was meant", 0,
     "bindings answering true where the interface tests for nothing"),
    # A binding spread into a vararg call, answering nothing. Nothing is
    # unpacked at these sites, so no short-return check reads them: the count
    # *is* the payload, and zero means the call runs its loop zero times and
    # the subsystem behind it does nothing. GetChatWindowMessages answered
    # nothing and that was the whole of chat - ChatFrame_OnLoad registers a
    # chat frame for no CHAT_MSG_ event at all, every one comes from the line
    # this feeds, so the window showed nothing from login to logout while every
    # message parsed correctly. Zero, and the stub was put back and seen to
    # trip it. 2s.
    ("framexml_vararg_spread.py",
     r"^(\d+) answer nothing at all", 0,
     "bindings spread into a vararg call that answer nothing"),
    # A C binding for a name FrameXML declares itself never runs: bindings are
    # registered in LuaEngine::initialize and the interface is read after, so
    # the later definition wins. Nothing else reports it - the binding compiles,
    # the name resolves, and every sweep that counts bound names counts it.
    # Usually the arrangement is deliberate and FrameXML's version wraps the
    # binding under another name; the three that do are listed in the tool with
    # what settled each. Zero, and dropping one from that list reports it. 2s.
    ("framexml_lua_override_check.py",
     r"^(\d+) C binding\(s\) doing real work that FrameXML overrides", 0,
     "C bindings FrameXML overrides, so they never run"),
    # GameTooltip setters that answer with a no-op, so the tooltip is blank.
    # A tooltip setter is the whole content of a tooltip: no error, no partial
    # result, just an empty box on one panel while every other hover works.
    # Eight on 2026-08-05, four fixed - SetTradeTargetItem (its own twin was
    # written and it was not), SetShapeshift (the stance bar, on screen the
    # whole time for five classes), SetMerchantCostItem, SetLFGDungeonReward.
    # The four left have nothing behind them to print; each is named in the
    # tool.
    ("tooltip_setter_check.py",
     r"^(\d+) answered by the no-op fallback", 0,
     "tooltip setters that leave the tooltip blank"),
    # The loud half of the same question, and the one that must stay zero: a
    # tooltip setter that is neither implemented nor allowlisted raises and
    # takes the OnEnter with it.
    ("tooltip_setter_check.py",
     r"^(\d+) neither implemented nor allowlisted", 0,
     "tooltip setters that raise"),
    ("chat_type_coverage_check.py",
     r"^(\d+) chat type\(s\) SendChatMessage does not map", 0,
     "chat types FrameXML can send that SendChatMessage does not map"),
    ("emote_coverage_check.py",
     r"^(\d+) emote token\(s\) DoEmote cannot answer", 0,
     "emote tokens FrameXML can send that DoEmote cannot answer"),
    ("client_command_bridge_check.py",
     r"^(\d+) client command\(s\) FrameXML's chat cannot reach", 0,
     "client slash commands FrameXML's chat cannot reach"),
    ("global_vs_method_check.py",
     r"^(\d+) global\(s\) called by FrameXML and bound only", 0,
     "globals FrameXML calls that exist only as a widget method"),
    # Two, and each is safe for its own reason - which is why they are listed
    # rather than filtered. GetWintergraspWaitTime is guarded inside the same
    # expression that compares it (`nextBattleTime and nextBattleTime > 60`,
    # and `and` short-circuits); GetMapDebugObjectInfo would raise on
    # `size > 1`, but the loop that calls it runs
    # `for i=1, GetNumMapDebugObjects()` and that answers zero, so it never
    # runs at all.
    #
    # It was two, then three when the search stopped reading only bindings
    # written as named functions - 750 of 1322 - and is two again now that it
    # reads which *return position* was compared. A binding that answers a
    # boolean first and numbers after is correct and common (GetLFGQueueStats
    # leads with hasData, then thirteen numbers), and knowing only that the
    # body pushes a boolean somewhere called five of those a fault.
    ("framexml_bool_vs_number.py",
     r"^(\d+) binding\(s\) answer a boolean or nil", 2,
     "bindings answering a boolean or nil where a number is compared"),
    # The other half of the same fault, and the half that raises rather than
    # quietly taking the wrong branch: FrameXML hands a widget's answer
    # straight to another binding, and luaL_optnumber treats a boolean as
    # neither absent nor convertible. GetChecked answered a boolean and
    # QueryAuctionItems read it as isUsable, so the auction browse raised
    # before sending and the search came back empty with nothing logged -
    # false is not nil, so an unticked box raised too. Zero, because there is
    # no benign version: the callee asked for a number.
    ("framexml_bool_vs_number.py",
     r"^(\d+) boolean answer\(s\) handed to a binding that reads a number", 0,
     "booleans passed where the receiving binding reads a number"),
    # The third face of the same fault, and the one that cost the most: a
    # binding answering a number where FrameXML uses the answer as a name.
    # GetGuildRosterInfo gave the class id where classFileName was wanted, so
    # `if ( classFileName ) then RAID_CLASS_COLORS[classFileName]` passed its
    # guard, found nothing, and read a field off nil inside GuildStatus_Update
    # - which took the whole guild roster down, but only once somebody was
    # online. GetWhoInfo had it too, from its own copy of the class table.
    #
    # Zero, because there is no benign version: the guard beside every one of
    # these sites is the caller saying it already handles the value being
    # absent, and an answer of the wrong kind walks straight past it.
    ("framexml_key_returns.py",
     r"^(\d+) binding return\(s\) of the wrong kind for the table they index", 0,
     "bindings answering the wrong kind of key for the table it indexes"),
    # 37 until the interface became FrameXML's rather than one of two, in
    # 17f14e941. This sweep greps framexml_takeover.cpp for frame names, and
    # that commit deleted the defaults list, the candidates tier and every
    # suppression row - on purpose, because a suppression row outlives its
    # element and hiding FrameXML's frame after the client's own drawing is
    # gone leaves a blank. Thirty-four names went out of the file with them:
    # the bags, the party frames, the static popups, the raid warning, the
    # world state frames, the quest log detail, the dungeon finder popups and
    # the micro menu buttons. Measured, not assumed - the v3.1.7 table against
    # this same interface answers 39.
    #
    # None of the thirty-four can be the fault this looks for. That fault is a
    # frame on screen twice, which needs this client to draw its own copy, and
    # for every one of them that copy was deleted in the same release.
    #
    # The C++ side already gets this right: the runtime report skips an element
    # whose clientDraws is false (framexml_takeover.cpp:394, "FrameXML's is the
    # only one there is"). This sweep cannot, because the rows that mapped a
    # frame name to its element are the rows that were removed - so it now
    # counts names that were taken out deliberately, and the honest reading of
    # the number is "names not written in that file" rather than "nobody has
    # decided". The runtime report is the one to trust for this class now.
    ("framexml_unaccounted_frames.py",
     r"^\d+ top-level frames, (\d+) unaccounted", 73,
     "FrameXML frames neither handed over nor suppressed"),
    # The blind spot both widget-method sweeps had: they count the no-op
    # allowlist as answered, which is right for "does the call raise here" and
    # wrong for a caller that reads what comes back. A no-op returns nil, and
    # nil in a comparison raises one line later, inside a function that looks
    # unrelated. GetFieldSize sat in the allowlist while its one caller
    # compared a byte count against it, so the guild event log came out blank
    # whenever it had events to show. Zero, because there is no such thing as
    # a deliberate one: if a caller reads the answer, the method is not a no-op.
    ("framexml_noop_returns.py",
     r"^(\d+) whose answer is used where nil raises", 0,
     "no-op widget methods whose nil answer reaches a comparison"),
    # dispatchSlashCommand stops at the first handler and reports success even
    # when that handler errors, so any command FrameXML defines wins whether it
    # works or not. Zero is the honest ceiling for a handler that can do nothing
    # at all; the tool's second list - a dead call beside a live one - is two
    # Battle.net branches that cannot run and is not guarded.
    #
    # Zero still, after the tool stopped building its two populations from
    # `XML.rglob("*.lua")` and started asking the loader. The glob read 32 files
    # no interpreter opens - gluexml's 26, five FrameXML files no .toc Include
    # reaches, one addon file the manifest does not list - and not one of them
    # has a SLASH_ row or a SlashCmdList assignment in it, so the sweep sees the
    # same 151 names and 72 handler bodies either way. What that retires is the
    # habit of deciding the file list by its path. Canary, in memory: take
    # LeaveChannelByName away from the /leave handler - the one live call in it -
    # and this row goes 0 -> 1, which is the proof the ceiling is a bar and not
    # a silence.
    ("framexml_slash_shadowing.py",
     r"^(\d+) client command\(s\) whose handler has no live call", 0,
     "slash commands FrameXML takes over with a handler that cannot act"),
    # The blind spot the other arity sweep has by design: it skips handlers
    # that unpack at the top, because one handler usually serves many events.
    # Where a handler serves exactly one, that unpack IS the signature.
    ("framexml_handler_arity.py",
     r"^(\d+) single-event handler\(s\) unpacking more at the top", 0,
     "single-event handlers unpacking more than the client fires"),
    # What the two arity sweeps structurally cannot see: the count being right
    # while the values are in the wrong places. That is what the spellcast
    # events did - two fired where two were read, the second one wrong.
    #
    # Its own blind spot has a name now: ITEM_PUSH fires (itemId, count) where
    # a bag id and an icon were meant, and FrameXML unpacks it into arg1/arg2,
    # so neither side offers a kind to compare. The bag-push animation has
    # never played. Written up in the tool; it needs one look in-world to
    # settle the slot numbering, not more reading.
    ("framexml_event_order.py",
     r"^(\d+) argument\(s\) in the wrong position", 0,
     "event arguments of the wrong kind for the position they are in"),
    # The same question as framexml_event_order, asked of bindings instead of
    # events: the count is right and the values are in the wrong slots.
    ("framexml_return_order.py",
     r"^(\d+) return value\(s\) in the wrong position", 0,
     "binding return values of the wrong kind for their position"),
    # A panel that polls its own keybinding from inside its own draw stops
    # answering that key the moment the draw is gated off - which is what
    # handing the element over does. Three were live on 2026-08-05: the talent
    # frame, the guild roster and the dungeon finder.
    ("keybinding_route_check.py",
     r"^(\d+) that would stop working when the panel is handed over", 0,
     "keys that stop working when their panel is handed over"),
    # The other way a user action goes missing, and the one that cost the most
    # this week: the binding is reached, declines, and says nothing - so a verb
    # that refused and a verb that was never wired look identical from outside.
    # Three of the four found by hand were this shape, and the fourth,
    # DoTradeSkill, carried the right line at debug, which the log a report
    # arrives with does not include. Under it was a use-after-free no other
    # sweep here could see.
    #
    # Ceilings to ratchet, not zeroes to hold: most of these refusals are
    # correct and only unrecorded. The state arm is the one worth reading -
    # a lookup that missed is what a player walks into, where an argument
    # bound is the interface's to keep.
    #
    # One unit moved from the argument arm to the state arm on 2026-08-28 and
    # the totals are unchanged: PutItemInBag learned the bank's bag row, and its
    # guard went from `inventoryId < 20 || inventoryId > 23` to a pair of named
    # bools. The refusal is the same one and is still argument-bound - the id
    # comes from the interface - but the arms are told apart by whether the
    # condition contains a comparison, and a named bool has none.
    # 23 from 22 on 2026-11-14: SendAddonMessage to a party the player is not
    # in sends nothing and says nothing, because that is what the client does
    # 24 on 2026-11-14: InviteUnit with no name does nothing and says nothing,
    # as the client's does.
    # 25 on 2026-11-26 (FIXER R): CancelAuction on a pending sale sends nothing
    # and says nothing, and ConfirmLootSlot for a
    # slot that did not ask does nothing -
    # both as the client; ConfirmLootSlot's old guard counted one already.
    # 26 on 2026-11-28 (FIXER BM): UseInventoryItem with a slot outside
    # The client's ranges (the backpack, the buyback slots) does nothing and
    # says nothing, as the client's parser answers 0 and the client returns.
    # 27 on 2026-11-29 (FIXER BQ, T488): SendChatMessage with an empty text
    # (not AFK/DND) sends nothing and says nothing - the client returns 0
    # right after the chat type is read.
    ("silent_refusal_check.py",
     r"^(\d+) state or lookup refusal", 27,
     "action bindings that refuse on missing state and say nothing"),
    ("silent_refusal_check.py",
     r"^(\d+) argument-bound refusal", 27,
     "action bindings that refuse an out-of-range argument and say nothing"),
    # Zero, and it stays there: a refusal with a line already written is one
    # word from being useful, so there is no reason to carry any.
    ("silent_refusal_check.py",
     r"^(\d+) that speak below warning", 0,
     "refusals logged below the level a bug report carries"),
    # "Owned or suppressed" applied to dialogs one at a time. Seven were drawn
    # twice on 2026-08-05, three of them under the plain defaults. The shared
    # quest joined them later the same day, once QUEST_ACCEPT_CONFIRM started
    # being fired - which is exactly the day its reason stopped holding.
    #
    # Three left, each read: the duel countdown has no FrameXML counterpart at
    # all, the pet unlearn confirmation's CONFIRM_PET_UNLEARN exists here only
    # as a globalstring with no popup using it, and the battleground invite
    # needs CONFIRM_BATTLEFIELD_ENTRY, which nothing here fires. That last is a
    # thinner reason than the other two and stops holding the day it is wired.
    ("dialog_gate_check.py",
     r"^(\d+) with no ownership check", 2,
     "dialogs drawn without asking whether FrameXML draws them too"),
    ("api_shadowing_check.py",
     r"^\s*(\d+) to look at", 9,
     "names whose winner depends on load order"),
    # GameHandler forwards to the handlers it was split into, so its own copy
    # of a member is the fallback nothing takes. A writable accessor beside a
    # forwarding getter that hands out that copy gives a caller a list nobody
    # reads: the auction column sort reordered one and the mail sender backfill
    # filled in another, both to no visible effect and with nothing logged.
    # The second shape, and the one that got past the first arm: a member
    # handed out writable whose getter forwards, so the edit lands where
    # nothing reads. movement_handler cleared the gossip points of interest
    # that way and the markers stayed on the map.
    # The third shape: a writer that changes a member whose reader forwards.
    # resetDbcCaches cleared the talent and taxi caches on an expansion switch
    # while the getters beside them forwarded to the sub-handlers, so the
    # previous expansion's talents and flight points stayed live.
    ("forwarding_ref_check.py",
     r"^(\d+) writer\(s\) that change a member whose reader forwards", 0,
     "writers that change a member whose reader forwards"),
    ("forwarding_ref_check.py",
     r"^(\d+) member\(s\) edited through a reference nothing reads", 0,
     "members edited through a reference nothing reads"),
    ("forwarding_ref_check.py",
     r"^(\d+) member\(s\) written locally and read through a sub-handler", 0,
     "members written locally while every reader forwards"),
    # A function whose last caller moved away compiles, links and passes every
    # test. 102 members and six free functions had, across the GameHandler
    # decomposition and the FrameXML transition; what is left at two is a pair
    # the scan cannot see through, a call on a continuation line and a
    # multi-line qualified one. The .w* format headers are counted separately
    # because an unused accessor there is API rather than dead weight.
    ("dead_symbol_check.py",
     r"^(\d+) of those outside the \.w\* format headers", 2,
     "declared functions with no caller"),
    # `return 8` hands back the top eight of the stack, so a pop between the
    # values a binding built and its return slides the window down onto
    # whatever was underneath. GetAddOnInfo shipped that way: the entry table
    # arrived as the name and loadable as nil, so every addon read as
    # unloadable. Zero, and the tool is verified against the code as it stood
    # before the fix.
    ("lua_return_window_check.py",
     r"^(\d+) that pop after building them", 0,
     "bindings that pop after building their return values"),
    # One fact in two files is this codebase's commonest fault, and the four
    # pairs that remain are judged and named in the tool itself: two forwarding
    # facades, the classic and WotLK item queries, and the in-world versus
    # paper-doll geoset pick. Anything else is new.
    #
    # Only the cross-file number is pinned. The within-file count is reported
    # but not ratcheted, because it moves for reasons that are not regressions:
    # collapsing a four-line filter into a call brings previously separated
    # code within one twelve-line window, and the count goes up while the
    # duplication goes down. It did exactly that on the WMO queries.
    # Measured in code lines, so dense commenting is not penalised and removing
    # a comment cannot improve the number. The duplication sweeps above are at
    # zero, leaving function length as the remaining structural measure. The
    # largest entries are registration tables whose entries are inline lambdas.
    # The ceiling comes down as functions are split and must not go up.
    ("long_function_check.py",
     r"^(\d+) function\(s\) over \d+ code lines", 30,
     "functions too long to hold in one's head"),
    ("duplicate_block_check.py",
     r"^(\d+) file pair\(s\) sharing code", 0,
     "unjudged pairs of files sharing a block of code"),
    # The same fact as a data table, which the block checker above says outright
    # it cannot see: 627 tables of four or more items with three or more distinct
    # values, of which six are written out in more than one file and six more
    # are settled here with a reason.
    #
    # Most of the six are one fact in two or three places and drift the way two
    # copies always drift: the reputation rank floors, the six resistances twice,
    # the five Horde race ids in three places - two of those three in the same
    # translation unit. Two are the same *shape* rather than the same fact, and
    # reading each is what tells them apart: the 0|1|2|0|2|3 that celestial's draw
    # order and weather's share, and a quarter-extent initializer that appears
    # twice in the screen effects pair.
    #
    # The largest that came down was the SPELL_FAILED_ name table, all 187 rows of
    # it written out in both combat_handler.cpp, where a pet's refused cast is
    # worded, and spell_handler.cpp, where the player's is. The client spells those
    # names in one switch: 187 literals, cases 0 through 0xba with no hole in
    # between, SPELL_FAILED_UNKNOWN as the fall-through. Reading that switch over
    # both copies found no row the other lacked and no row spelled differently -
    # which is what one switch guarantees and what two hand-copied 187-row tables do
    # not; a result named in one handler and not the other is two answers to one
    # code. It is one table in cast_failure_error.hpp now, prefix and all, since the
    # prefix is part of what the client returns and three call sites used to paste
    # it on.
    #
    # The one before it: the grey-level gap, written out here three times - kGreyGap
    # behind the greeting's quest-trivial test, kGreyGap again behind UnitIsTrivial,
    # and a kGreyRange of the same rows deciding when a nameplate turns its level
    # grey. The client really does keep three tables there, but read out of .rdata
    # all twenty rows of each agree, so the copies were three spellings of one fact
    # and could drift apart over something the client states once. It is
    # game::triviality::greyGap now, and what stayed with each caller is what grey
    # means to that caller - which is the part that was never shared.
    #
    # Two came down before that, and they were one client table copied three ways
    # each: the power tokens, written out by the combat log's energize line, by a
    # failed cast naming the power it wanted and by UnitPower's display; and the
    # power divisors, written out twice. They are kLuaPowerNames and kPowerDivisors
    # in lua_api_helpers.hpp now. What the merge left apart on purpose is what each
    # site answers past the seventh power - the client hands the combat log an empty
    # string there, UnitPower answers MANA, and the cast-failure lookup answers
    # nothing so its caller can tell that the spell wanted a bar this client has no
    # row for. Those are three different questions, and a shared table that
    # flattened them would have been the wrong kind of tidy.
    #
    # One that came down before these: the 29-entry inventory-type table was a
    # namespace table in the item-query bindings and a function-local one in the
    # inventory bindings, both 29 entries in the same order, one naming a tooltip
    # slot and the other driving IsEquippedItemType's matching - so a slot added to
    # one and not the other would have had the tooltip name a slot the matcher
    # could not answer. It is kLuaInvTypes in lua_api_helpers.hpp now, beside the
    # two power tables and the other shared tables, and both bindings read it.
    ("duplicate_table_check.py",
     r"^(\d+) written out in more than one file", 6,
     "data tables written out in more than one file"),
    # The same drift question one level smaller: a magic number survives a
    # rewording that the block scan would miss, which is how one spell id came to
    # sit in five differently-formatted lists of druid forms, three of them the
    # trio the stance bar walks. 1382 distinctive literals in the tree, 92 of them
    # written out in three or more files.
    #
    # Read the rows as questions, not as a backlog: the widest one today, 0x2000
    # in twenty files, is kTypeGuardian in one block of combat_log.hpp,
    # kMissAbsorbed ten lines later, and the flag a fall counts as far in
    # entity.hpp - three flag spaces the tool cannot tell apart because it reads
    # values and nothing else. So this ceiling is for the count moving, and the
    # tool's header now says outright that the top of its list is not all signal -
    # the claim that it was is what let a row like that pass as found work.
    ("repeated_literal_check.py",
     r"^(\d+) written out in three or more files", 92,
     "distinctive literals written out in three or more files"),
]

# Prose rather than a count: the chunk checker says one of two sentences.
# Three more that were written, left outside this guard, and quietly kept
# working. Being outside it is not harmless - a sweep nobody runs finds its
# fault on the day someone happens to run it rather than the day it broke.
#
# Each of these three was canaried before it was pinned: the defect it claims
# to catch was written into a live interface file and each count went 0 -> 1.
# One of the written-up sweeps is still *not* here: framexml_nil_arithmetic's
# zero line stayed clean with its own fault sitting in a loaded file, so
# pinning it would add a guard that cannot fail. (It still earns its keep by
# hand: the line that found the calendar bug is its "carriers a live file
# reaches", which is 1 rather than 0 and so has no ceiling to pin.)
#
# framexml_for_limit_check was in that same sentence until 2026-11-01 and moved
# into the table above, canary and all. The reason it could not fail turned out
# to be a bug in the sweep - it read half the tree whichever way its path was
# named - and a fault sitting on the unread half reads exactly like a sweep that
# cannot fail. Worth remembering as the shape of the mistake: "this check can
# never fire" and "this check is not looking" look identical from here.
CHECKS += [
    ("framexml_contract_check.py",
     r"^(\d+) arity, \d+ return-count", 0,
     "bindings needing an argument the interface calls bare"),
    # The third number on that same line. It is graded separately because it
    # moved twice today for opposite reasons: widening the sweep to the loader's
    # whole file list (the addon handlers and the XML script bodies were not
    # being read at all) produced a candidate nobody had ever seen, and it then
    # proved to be manufactured - the calendar's handler tests two events in one
    # branch and re-tests one of them around the unpack, so the argument read
    # belongs to GUILD_ROSTER_UPDATE, which this client fires with one, while
    # the sweep charged it to PLAYER_GUILD_UPDATE, which it fires with none.
    # Canaried after the fix rather than before: an unpack of two names from
    # PLAYER_GUILD_UPDATE written into minimap.lua took the line 0 -> 1, and the
    # file went back byte for byte.
    ("framexml_contract_check.py",
     r"return-count, (\d+) event candidates", 0,
     "an event handler unpacking more names than the client ever fires"),
    # One, and it is the same adjudication as the MovieRecording rows under
    # framexml_api_gap above: minimap.xml's tooltip OnUpdate concatenates
    # MovieRecording_GetTime, which nothing answers. It runs only inside
    # MiniMapRecordingButton, declared hidden="true", whose only Show() in the
    # tree is behind MovieRecording_IsRecording() - which this client answers
    # false - so the button never appears, its OnEnter never sets
    # MINIMAP_RECORDING_INDICATOR_ON, and the body never runs. The name is not
    # in the executable either: the stem "MovieRecording" does not occur in
    # the client executable at all.
    #
    # The count moved from 0 to 1 because the sweep grew eyes, not because the
    # tree grew a fault. It read `framexml/*.lua` and `addons/*/*.lua` before, so
    # it read no `.xml` at all - and 162 of the 343 files the loader opens are
    # XML, every script body in them a Lua chunk the client installs. Canaried
    # on the new half: a fault written into minimap.xml's OnUpdate body took the
    # line 1 -> 2, and the file went back byte for byte.
    ("framexml_nil_use_check.py",
     r"^(\d+) missing functions used where nil raises", 1,
     "missing functions used where nil raises"),
    ("framexml_method_check.py",
     r"^(\d+) methods called that neither the metatable nor the known set", 0,
     "widget methods nothing answers at all"),
    # The one fault here that is not a wrong answer but a dead process. Lua
    # gives a binding twenty slots above its arguments and pushing past them
    # writes outside the stack - GetChildren on UIParent, with 267 of them,
    # died in realloc rather than raising. Canaried by removing each of the
    # three guards in turn; all three are reported.
    ("lua_stack_room_check.py",
     r"^(\d+) binding\(s\) push per row without asking for the room", 0,
     "bindings pushing a value per row with no room asked for"),
]

SENTENCES = [
    # The one check that opens the panels rather than reading about them. A
    # widget method that exists and answers nil is not a missing name, not a
    # short return and not a type mismatch, so it passes every static sweep
    # here and raises the first time a handler reaches through it - which is
    # what kept the calendar shut. Canaried: with the region GetParent binding
    # removed, this reports the calendar and nothing else.
    ("framexml_addon_open_check.py",
     "without raising, and none raises while the interface ticks",
     "a load-on-demand panel that raises on being opened or ticked"),
    ("bootstrap_chunk_check.py",
     "every local they use is declared in the chunk that uses it",
     "a bootstrap chunk using a local another chunk declared"),
    # The other one that builds rather than reads. A schema row can be right in
    # every static check and still draw a dropdown whose text belongs to a
    # different index - both halves correct, the mapping between them wrong,
    # which is what the login screen's parallax control did.
    #
    # It covers what a panel promises a player: a control shows the value it
    # holds, a dropdown shows the label its index names and writes that index
    # when chosen, moving a control writes the setting, Defaults puts every
    # setting back, Cancel leaves the panel as it was found while Okay keeps a
    # change against a Cancel after it, a quality preset moves what it covers
    # without asking for less than the one below, a value past the end of a row
    # is held to it, and a CVar a Blizzard control writes reaches its setting.
    #
    # Each was canaried against a fault this codebase had. The report names
    # which promise broke and for which setting.
    # What an unset CVar reads as, said twice: GetCVar answers the interface,
    # storedCVarValue answers the client where the setting is used. Both are
    # individually reasonable and both sides work; a difference only shows on
    # screen, as healing numbers over an unticked box. Canaried by moving one.
    # Settings kept in the config and acted on by nothing. A value written and
    # read back looks like a working setting from every angle: the key is there,
    # it survives a restart, the field holds what the file said. None of that
    # asks whether anything acts on it, and three fields from the chat window
    # this client no longer draws were kept that way for a long time.
    ("persisted_but_unread_check.py",
     "is read by something that uses it",
     "a setting kept in the config file that nothing acts on"),
    # The apply-once latches. A saved setting reaches its subsystem on the first
    # frame that subsystem exists, and a bool remembers that it has. Latching as
    # soon as the *outer* thing existed is how gamma came to be read from the
    # file and handed to nothing - the pipeline is built after the renderer, and
    # the latch only waited for the renderer. Canaried by hoisting one
    # assignment out of its guard.
    ("startup_latch_check.py",
     "is set inside the test for the thing it applies to",
     "a saved setting marked delivered on a frame where nothing took it"),
    # A setting bound, applied, saved and loaded, with nothing anywhere to
    # change it. Three are in that state on purpose and are named in the script.
    ("settings_without_a_control.py",
     "has something to change it with",
     "a setting reachable only by editing settings.cfg by hand"),
    # Feature detection against an interface whose missing names answer with a
    # truthy no-op. Escape shipped asking three close-functions this way: the
    # first answered whether or not it existed, and the press never reached the
    # branch that opens the game menu.
    ("interface_feature_check.py",
     "a missing one cannot answer",
     "a Lua global tested for truth, which a missing one passes"),
    # What this client draws itself, scaled to the screen. Four things pick a
    # default from the height and they have to pick the same, or neighbouring
    # parts of one HUD come up at different sizes - the buff bar was at 2.0 on a
    # 2160-line screen with everything beside it at 1.2. Canaried by putting one
    # back on the steps it used.
    ("settings_display_scale.py",
     "follows the screen the same way",
     "a default that does not scale with the screen the way the buff bar does"),
    # The file itself, moved value by value and read back. The restart check
    # drives settings through Lua, which cannot reach where the quest tracker
    # sits or how big the chat window is - and those are in the same file. The
    # count is pinned because the values come from the file being checked: a key
    # that stops being written is one fewer thing checked, not a failure.
    ("settings_file_round_trip.py",
     "is there when it is read back",
     "a value that does not survive being written to the settings file and read"),
    # The only check here that restarts. Everything else watches a setting
    # inside one run, and coming back is the whole of what a setting is for:
    # two runs over one config root, the first setting them and the second
    # reading its config from disk the way the client does. Canaried by taking
    # out the write-back to the CVar store, which brings all four back on their
    # defaults.
    ("settings_survive_restart.py",
     "still there in the next",
     "a setting that does not survive a restart"),
    # Blizzard's sliders against the room the settings behind them have. Two
    # handed over numbers their setting could not hold: Ground Density counts
    # doodads against a proportion, and Mouse Sensitivity is a multiplier
    # against an amount. Neither read as a slider doing nothing - each position
    # wrote a different number - so this follows the whole chain, the declared
    # range through the binding's scale to the loader's clamp. Canaried by
    # taking either scale back off, which names that slider and its numbers.
    ("cvar_slider_range_fit.py",
     "lands inside the range its setting holds",
     "a Blizzard slider handing over a number its setting has no room for"),
    # And the same defaults against the game's own tables, which declare one
    # beside each CVar their panels drive. Six differ on purpose and are named
    # in the script with where the registration says so; this is for a seventh
    # nobody decided on.
    #
    # The sentence was out of date: the sweep reworded its clean line - it names
    # how many of the compared names are the registered disagreements now - and
    # this still asked for "matches the game's own, but for", which the current
    # output does not contain. A stale SENTENCES entry fails loudly rather than
    # silently, so it would have read as a broken sweep the day someone
    # installed an interface to read; it has never run anywhere that has one.
    ("cvar_default_vs_blizzard.py",
     "matches the game's own;",
     "a default differing from the game's own with no reason recorded"),
    ("cvar_default_agreement.py",
     "answers the interface the same way",
     "a CVar meaning one thing to the options panel and another to the client"),
    ("framexml_settings_control_check.py",
     "every control shows the value it is given",
     "a settings control not keeping one of the promises its panel makes"),
    # The Warden emulator's stub branch - the code that compiles when Unicorn
    # is absent - is compiled by no configuration anyone here runs, so it rots
    # in place; issue #115 was exactly that. This re-runs each such
    # translation unit's real compile command minus -DHAVE_UNICORN and minus
    # the precompiled header, which has to go too or the compiler is handed the
    # state the define was on and the mismatch never surfaces.
    #
    # Two units today, and both parse. The all-clear is asked for as a sentence
    # rather than a number because the number is not a quality bar: it is how
    # many translation units carry the branch, and it going up would mean
    # another unit grew one, not that anything got worse. The tree configured
    # without Unicorn prints the same line with a zero in it, which is the
    # stronger statement - the stub branch is what that build compiles anyway.
    #
    # This tool had never run on Windows at all: POSIX shlex ate the backslashes
    # out of the compiler's path, and past that an MSYS2 c++ invoked by absolute
    # path from a PATH that does not carry its bin directory exits 1 without
    # printing a word. Both are written out in the tool's own header, and the
    # second is the trap building-wowee-locally already records for ordinary
    # builds - it just took a compile for the sweep to fall into it.
    # File-format knowledge that has to live in one place: the four decodes this
    # tree has actually duplicated (the ADT layer alpha, the chunk-under-a-point
    # lookup, and two others), each with a pattern only that knowledge produces,
    # so a hit anywhere else is a second copy or a new caller that should go
    # through the owner. Four pieces, and the all-clear is that each lives in one
    # place - which is what it cost to learn: the alpha decode had three copies
    # and the fix that filled a four-bit alpha map's unpainted last row went into
    # the one the grass uses while the ground kept drawing the strip.
    ("format_knowledge_check.py",
     "Each lives in one place.",
     "a file-format decode that exists in more than one file"),
    ("unicorn_stub_check.py",
     "translation unit(s) compile without Unicorn",
     "the Warden stub branch still parses without Unicorn"),
]


# The game data a sweep reads is not in the repository. Data/expansions and
# Data/opcodes are tracked; the extracted interface and the DBC files are the
# player's own, so CI has a Data directory with neither in it.
#
# A sweep whose input is absent does not report zero - it reports whatever it
# can see, which is nothing, and the shape of that report is not the shape this
# guard reads. Eleven of them came back either unreadable or wildly over
# ceiling on a checkout without the interface: framexml_promised_frames counted
# 226 frames "nothing declares" because nothing declares anything when there
# are no XML files to declare it in.
#
# Skipped and said so, which is what the framexml_run checks below already do.
# A guard that cannot see its subject must say so rather than pass or fail.
_SERVER_SRC = os.environ.get("WOWEE_SERVER_SRC", "").strip()

DATA_INPUTS = {
    "Data/interface": ROOT / "Data/interface",
    "Data/db": ROOT / "Data/db",
    # The server source these compare against is a separate local clone, so it
    # is absent everywhere except a machine that has one. WOWEE_SERVER_SRC says
    # where; unset means the sweep has nothing to read and is skipped rather
    # than failed. This named one contributor's home directory until now, which
    # meant a clone anywhere else was skipped as if it were not there.
    "WOWEE_SERVER_SRC": (pathlib.Path(_SERVER_SRC) if _SERVER_SRC else None),
}


def missing_input(tool):
    """The input this sweep needs and this checkout does not have."""
    try:
        source = (TOOLS / tool).read_text(encoding="utf-8")
    except OSError:
        return None
    for path, directory in DATA_INPUTS.items():
        # None is an input whose location was never given, which is missing in
        # the same way a directory that is not there is missing.
        if path in source and (directory is None or not directory.is_dir()):
            return path
    # The headless runner is not part of the default build, so a sweep that
    # drives it has nothing to drive until someone asks for that target. The
    # checks further down already report this as a skip; a sweep in the tables
    # above went to the failure list instead.
    if "framexml_run" in source and not (ROOT / "build/bin/framexml_run").is_file():
        return "build/bin/framexml_run"
    # Same for a sweep that re-runs the build's own compile commands: without a
    # configured tree there is no command to re-run, and the sweep's answer to
    # that is a reason and exit 1, which is not a fault to report.
    if "compile_commands.json" in source and not (
            ROOT / "build/compile_commands.json").is_file():
        return "build/compile_commands.json"
    return None


#: Sweeps that plant their own canaries and so need no population line: each
#: reintroduces the fault it looks for and fails if it is not reported, which
#: is a stronger statement than any count.
SELF_CANARYING = {"bounded_log_check.py", "copy_paste_axis_check.py"}

#: Sweeps that write into the tree while they run - a planted source file, a
#: header or a layout file changed and put back. Run alone they disturb
#: nothing; run beside another sweep that reads the same tree, they can be
#: what it reads. They are part 0, which ctest runs before the others.
TREE_WRITERS = SELF_CANARYING | {"unused_sample_check.py", "dbc_column_agreement_check.py"}

#: The checks that drive framexml_run, below main's tables. One unit: they
#: share the runner's config root, which is why they run one after another.
FRAMEXML_RUN = "framexml_run"

#: Rough seconds per sweep (2026-12-26, Windows, under load), to spread the
#: slow ones over the parts. Only the balance depends on these; which part a
#: sweep lands in never decides whether it runs. Unlisted: one second.
COST = {
    "handler_twin_check.py": 49, "function_similarity_check.py": 40,
    "silent_refusal_check.py": 33, "persisted_but_unread_check.py": 20,
    "dead_symbol_check.py": 20, "timed_log_check.py": 16,
    "read_never_written_check.py": 16, "unused_member_check.py": 15,
    "duplicate_table_check.py": 14, "settings_persist_check.py": 12,
    "duplicate_block_check.py": 8, "pipeline_recreate_check.py": 8,
    "repeated_literal_check.py": 7, "lazy_load_latch_check.py": 7,
    "format_knowledge_check.py": 7, "tool_duplication_check.py": 6,
    "parsed_never_read_check.py": 6, FRAMEXML_RUN: 10,
}


def units():
    """Every sweep this guard runs, each once, and the framexml_run checks."""
    seen = []
    for tool, *_ in CHECKS + SENTENCES:
        if tool not in seen:
            seen.append(tool)
    return seen + [FRAMEXML_RUN]


def parts(n):
    """Each unit's part out of 0..n: 0 the tree writers, the rest spread by cost.

    Deterministic - sorted by cost, then name, each to the lightest part so far -
    so the same tree splits the same way on every machine.
    """
    assigned = {u: 0 for u in units() if u in TREE_WRITERS}
    load = [0] * (n + 1)
    rest = sorted((u for u in units() if u not in TREE_WRITERS),
                  key=lambda u: (-COST.get(u, 1), u))
    for u in rest:
        k = min(range(1, n + 1), key=lambda i: (load[i], i))
        assigned[u] = k
        load[k] += COST.get(u, 1)
    return assigned


def verify_parts(n):
    """Every row of both tables and the framexml_run checks in exactly one part.

    Counted per row, not per sweep: a tool with three rows is three checks, and
    a part that ran the tool but skipped a row would be a check lost.
    """
    assigned = parts(n)
    rows = ([("check", tool, what) for tool, _, _, what in CHECKS] +
            [("sentence", tool, what) for tool, _, what in SENTENCES] +
            [("run", FRAMEXML_RUN, "framexml_run checks")])
    per_part = [[] for _ in range(n + 1)]
    for row in rows:
        homes = [k for k in range(n + 1) if assigned.get(row[1]) == k]
        if len(homes) != 1:
            print(f"  NOT IN EXACTLY ONE PART: {row}")
            return 1
        per_part[homes[0]].append(row)
    together = sorted(r for part in per_part for r in part)
    if together != sorted(rows) or len(set(units())) != len(assigned):
        print("  the parts together are not the whole")
        return 1
    for k, part in enumerate(per_part):
        tools = sorted({r[1] for r in part})
        print(f"  part {k}/{n}: {len(tools):>3} sweeps, {len(part):>3} checks, "
              f"~{sum(COST.get(t, 1) for t in tools)} s")
    print(f"  together: {len(set(assigned))} sweeps, {len(together)} checks - "
          f"the whole guard ({len(rows)} checks), each once")
    return 0


#: What each tool printed to stdout, kept apart from stderr for the population
#: rule below: a traceback carries line numbers, and counting those would let a
#: sweep that crashed satisfy a check meant to prove it looked at something.
# Where the runner keeps its config for these checks.
#
# It reads the CVar store at start-up, so a run inherits whatever the last one
# left - and the checks below drive it from several places, as do two of the
# scripts in TOOLS. Setting it here gives this guard's own runs one root; a
# script that wants its own overrides it in the environment it passes on. The
# alternative is a check whose result depends on which other check ran first.
_OWN_CONFIG_ROOT = "WOWEE_CONFIG_ROOT" not in os.environ
os.environ.setdefault("WOWEE_CONFIG_ROOT", str(ROOT / "logs/sweep_guard_config"))

STDOUT = {}


def run(tool):
    out = subprocess.run([sys.executable, str(TOOLS / tool)],
                         capture_output=True, text=True)
    STDOUT[tool] = out.stdout
    return out.stdout + out.stderr


def check_rebuild_idiom():
    """`panel:Hide(); panel:Show()` must fire OnHide and then OnShow.

    That pair is how FrameXML asks a panel to rebuild itself, and it is the
    entire body of QuestFrame's handler for QUEST_DETAIL, QUEST_PROGRESS,
    QUEST_COMPLETE and QUEST_GREETING - the four NPC dialogs. Everything those
    panels display is positioned by QuestInfo_Display, which runs from OnShow
    and nowhere else.

    It is worth a guard of its own because of how it fails. Firing OnShow is
    noticed by comparing a frame against the last state anything reported for
    it, and a change that undoes itself before anything looks leaves nothing to
    compare - the panel opens, the buttons work, and the text keeps the place
    its XML gave it, outside the scroll frame that clips it. Nothing raises and
    nothing is logged.

    All three cases, because the middle one is only right if the outer two are:
    a plain Show() must fire, the pair must fire both, and a redundant Show()
    on something already shown must stay silent.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    # The interface, not merely the directory that would hold it. A checkout
    # that has never extracted the game still has Data/ - expansions, misc and
    # opcodes are committed - so `data.is_dir()` was true on a tree with no
    # FrameXML in it, and every probe below ran against an interface that had
    # not loaded: five of them failed reporting ContainerFrame1 as nil and a
    # greeting frame that does not exist. A guard that cannot see its subject
    # says so, which is what missing_input already does for the sweeps in the
    # tables above.
    data = ROOT / "Data"
    what = "the Hide();Show() rebuild idiom fires OnHide and OnShow"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    setup = (
        "P = CreateFrame('Frame', 'SweepRebuildProbe', UIParent)\n"
        "P:SetPoint('TOPLEFT', UIParent, 'TOPLEFT', 10, -10)\n"
        "P:SetWidth(50) P:SetHeight(50)\n"
        "SHOWN = 0 HIDDEN = 0\n"
        "P:SetScript('OnShow', function() SHOWN = SHOWN + 1 end)\n"
        "P:SetScript('OnHide', function() HIDDEN = HIDDEN + 1 end)\n"
        "P:Hide()\n"
    )
    argv = [
        str(exe), str(data), setup,
        "--tick:1",
        "SHOWN = 0 HIDDEN = 0 P:Show()",
        "--tick:1",
        "if SHOWN ~= 1 then error('a plain Show() did not fire OnShow - this "
        "check cannot see OnShow at all, so its other answers mean nothing') "
        "end",
        "SHOWN = 0 HIDDEN = 0 P:Hide() P:Show()",
        "--tick:1",
        "if HIDDEN ~= 1 or SHOWN ~= 1 then error('Hide();Show() fired OnHide x'"
        "..HIDDEN..' OnShow x'..SHOWN..', wanted one of each - a panel asked to "
        "rebuild itself will not') end",
        "SHOWN = 0 P:Show()",
        "--tick:1",
        "if SHOWN ~= 0 then error('Show() on an already-shown frame fired "
        "OnShow, which re-runs handlers retail does not') end",
    ]
    try:
        out = subprocess.run(argv, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return False, what + " (timed out)"
    if out.returncode == 0:
        return True, what
    # The runner echoes each expression back on its own `== ` line before
    # running it, so the text of a failing check appears in the output whether
    # or not it fired. Only the indented lines under it are what was raised -
    # matching on the message alone reported this as broken while it worked.
    detail = next((ln.strip() for ln in (out.stdout + out.stderr).splitlines()
                   if ln.startswith("   ") and "OnShow" in ln), "")
    return False, what + (" - " + detail if detail else "")


def check_removed_controls_are_gone():
    """Every control the client removes is gone, and still names a real frame.

    kRemovedControlsLua names about thirty frames and takes each off its panel.
    It is one Lua chunk, so one syntax error anywhere in it stops the whole list
    applying and every control it ever removed comes back - offering settings
    this client cannot honour, silently, with the game running and nothing
    raised. That happened once, from a comment written with // instead of --.

    Names go stale the same way. A frame renamed or misspelled removes nothing,
    and the list keeps claiming it. Nine entries once named CVars rather than
    the controls in front of them, and four more named a nesting that does not
    exist, all reading as a tidy list of handled settings.

    The first thing checked is a control that must NOT be removed. Without it a
    probe that cannot see visibility at all would report a clean list.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "the controls this client removes are gone, and still name frames"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what

    header = (ROOT / "include/addons/addon_lua_snippets.hpp").read_text(errors="ignore")
    start = header.find("kRemovedControlsLua")
    end = header.find(')LUA', start) if start != -1 else -1
    if start == -1 or end == -1:
        return False, what + " - kRemovedControlsLua not found"
    body = header[start:end]
    # The control list only: the category list below it is checked separately.
    listing_src = body[:body.find("kRemovedCategories")] if "kRemovedCategories" in body else body
    names = re.findall(r'^\s*"([A-Za-z0-9_]+)",\s*(?:\.\w+\s*=\s*)?$', listing_src, re.M)
    cats = re.findall(r'^\s*"([A-Za-z0-9_]+Panel)",\s*(?:\.\w+\s*=\s*)?$',
                      body[body.find("kRemovedCategories"):], re.M) if "kRemovedCategories" in body else []
    if not names:
        return False, what + " - no removed control names parsed"

    # A control deliberately left alone, so this probe has something that must
    # still be visible. If it ever gets removed, pick another.
    live = "InterfaceOptionsCombatPanelEnemyCastBarsOnNameplates"
    listing = ", ".join(f'"{n}"' for n in names)
    catlist = ", ".join(f'"{c}"' for c in cats)
    probe = (
        f"local live = _G['{live}']\n"
        "if not live or type(live.IsShown) ~= 'function' or not live:IsShown() then\n"
        f"  error('the control that must stay ({live}) is not shown, so this "
        "probe cannot tell a removed control from a kept one') end\n"
        f"local names = {{{listing}}}\n"
        f"local cats = {{{catlist}}}\n"
        "local bad = {}\n"
        "for _, n in ipairs(names) do\n"
        "  local f = _G[n]\n"
        "  if not f or type(f.GetName) ~= 'function' or f:GetName() ~= n then\n"
        "    bad[#bad+1] = n .. ' (names no frame)'\n"
        "  elseif f:IsShown() then\n"
        "    bad[#bad+1] = n .. ' (still shown)'\n"
        "  end\n"
        "end\n"
        # A page taken out of the list must not be offered by it either.
        "for _, c in ipairs(cats) do\n"
        "  local p = _G[c]\n"
        "  if not p then bad[#bad+1] = c .. ' (names no panel)'\n"
        "  elseif not p.hidden then bad[#bad+1] = c .. ' (still listed)' end\n"
        "end\n"
        "if #bad > 0 then\n"
        "  local shown = {}\n"
        "  for i = 1, math.min(4, #bad) do shown[i] = bad[i] end\n"
        "  local tail = (#bad > #shown) and (' and ' .. (#bad - #shown) .. ' more') or ''\n"
        "  error(#bad .. ' removed in name only: ' .. table.concat(shown, ', ') .. tail)\n"
        "end\n"
    )
    argv = [str(exe), str(data), "--lua:" + probe]
    try:
        out = subprocess.run(argv, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return False, what + " (timed out)"
    if out.returncode == 0:
        return True, what + f" ({len(names)} controls, {len(cats)} pages)"
    detail = next((ln.strip() for ln in (out.stdout + out.stderr).splitlines()
                   if ln.startswith("   ") and ("removed in name only" in ln
                                                or "must stay" in ln)), "")
    return False, what + (" - " + detail if detail else "")


def check_paragraph_wrapping():
    """A font string with a declared width and no height wraps inside it.

    `<AbsDimension x="285" y="0"/>` is WoW's wrapping paragraph and 240 font
    strings across the interface declare one - every quest description and
    objective, every mail body, every gossip greeting. The zero is not a
    missing height, it is "however tall the wrap makes me".

    Read as a request to be measured instead, the string keeps the width of
    whatever sentence it happens to hold and one line's height: it draws out
    through the side of the frame that clips it, and whatever anchors below it
    sits on top of the lines that should have pushed it down. Nothing raises.

    Both halves, because either alone can pass while the other is broken: the
    declared width has to survive, and the height has to follow the text.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "a font string with a declared width wraps inside it"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    # QuestInfoDescriptionText is the reported one and declares x=285 y=0.
    argv = [
        str(exe), str(data),
        "T = QuestInfoDescriptionText T:SetText('Short.')",
        "--tick:1",
        "W1 = T:GetWidth() H1 = T:GetHeight()",
        "T:SetText('A much longer line of prose that has to wrap onto at least "
        "three separate lines inside the two hundred and eighty five pixels "
        "its XML gave it.')",
        "--tick:1",
        "if T:GetWidth() ~= 285 or W1 ~= 285 then error('the declared width did "
        "not survive: one line '..W1..', many lines '..T:GetWidth()..', wanted "
        "285 for both - the string was sized from its text instead of wrapped "
        "inside its box') end",
        "if T:GetHeight() <= H1 then error('height did not grow with the text: "
        "one line '..H1..', many lines '..T:GetHeight()..' - everything "
        "anchored below this sits on top of it') end",
    ]
    try:
        out = subprocess.run(argv, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return False, what + " (timed out)"
    if out.returncode == 0:
        return True, what
    detail = next((ln.strip() for ln in (out.stdout + out.stderr).splitlines()
                   if ln.startswith("   ") and ("width" in ln or "height" in ln)),
                  "")
    return False, what + (" - " + detail if detail else "")


def check_binding_dispatch():
    """A key press reaches FrameXML's bindings, but not one the client answers.

    The interface ships 273 binding scripts and, until the dispatch existed, no
    press could reach any of them - a key bound in its own key-binding panel was
    recorded and then never honoured.

    The guard is really on the exclusion. A key answered by both the client and
    a binding is answered twice, and most bindings toggle something: twice means
    the panel opens and shuts on the one press, so the key reads as dead. That
    is worse than the gap it replaced and much harder to spot, because it looks
    exactly like the binding never ran.

    All three, since each alone can pass while the others are broken: a
    client-owned command must be declined, an unbound key must do nothing, and a
    command the client has no path for must actually run.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "key presses reach bindings, except ones the client answers"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    argv = [str(exe), str(data),
            "--bind:W",                                   # MOVEFORWARD, polled
            "--bind:B",                                   # TOGGLEBACKPACK, live
            "--bind:X",                                   # nothing bound
            "SetBinding('J', 'OPENALLBAGS')", "--bind:J"] # no client path
    try:
        out = subprocess.run(argv, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return False, what + " (timed out)"
    text = out.stdout + out.stderr
    wanted = [
        ("W -> declined MOVEFORWARD",
         "movement is polled every frame; a binding for it would move twice"),
        ("B -> declined TOGGLEBACKPACK",
         "the client opens the bags itself; a binding would shut them again"),
        ("X -> nothing bound to this key",
         "an unbound key must stay silent"),
        ("J -> ran OPENALLBAGS",
         "a command the client has no path for must actually run"),
    ]
    for needle, why in wanted:
        if needle not in text:
            return False, f"{what} - expected '{needle}' ({why})"
    return True, what


CLICK_EVERYTHING = (
    # Everything visible and mouse-enabled, clicked once.
    #
    # Visible only: clicking a button in a panel nobody opened raises for
    # reasons that are not faults. Mouse-enabled only: Click() bypasses that
    # check itself, so a sweep that skips it presses buttons the cursor could
    # never reach.
    #
    # The pcall here is not what reports a raise, and reading it is a mistake
    # that cost one clean-looking sweep across eight panels: a raise inside a
    # frame script is caught by the engine and handed to its error callback, so
    # pcall never sees it. The runner's own error report is the count that
    # means anything. This pcall only stops one dead button ending the sweep.
    "local names = {} "
    "for k, v in pairs(_G) do "
    "  if type(k) == 'string' and type(v) == 'table' and v.Click "
    "     and v.IsVisible and v.IsMouseEnabled and v.GetObjectType then "
    "    local ok, t = pcall(function() return v:GetObjectType() end) "
    "    if ok and (t == 'Button' or t == 'CheckButton') then "
    "      local vis, me = false, false "
    "      pcall(function() vis = v:IsVisible() me = v:IsMouseEnabled() end) "
    "      if vis and me then names[#names+1] = k end "
    "    end "
    "  end "
    "end "
    "table.sort(names) "
    # Hovered as well as clicked. A tooltip is built in OnEnter and nowhere
    # else, and the mail tooltip died there on a colour argument the interface
    # passes as an empty string - five hovers later the OnUpdate driving it was
    # unhooked for the session, and nothing said so on screen.
    "for _, n in ipairs(names) do "
    "  local b = _G[n] "
    "  if b then "
    "    if b.GetScript then "
    "      local enter = b:GetScript('OnEnter') "
    "      if enter then pcall(function() enter(b) end) end "
    "    end "
    "    if b.Click then pcall(function() b:Click() end) end "
    "    if b.GetScript then "
    "      local leave = b:GetScript('OnLeave') "
    "      if leave then pcall(function() leave(b) end) end "
    "    end "
    "  end "
    "end")


NPC_DIALOG_DATA = """
local LONG = "Kobolds have overrun the mine to the east and the miners are afraid to return. Clear them out and bring me the candles they carry as proof of your work."
GetTitleText     = function() return "A Test Quest" end
GetQuestText     = function() return LONG end
GetObjectiveText = function() return "Kill 10 Kobold Vermin." end
GetProgressText  = function() return "Have you dealt with the kobolds yet? They grow bolder each day." end
GetRewardText    = function() return "You have done well. Take this as a token of the town's gratitude." end
GetGreetingText  = function() return "Welcome, traveller. I have work that needs doing, if you are willing." end
GetNumAvailableQuests = function() return 1 end
GetNumActiveQuests    = function() return 1 end
GetAvailableTitle     = function() return "A Test Quest" end
GetActiveTitle        = function() return "An Older Task" end
GetAvailableQuestInfo = function() return false, 0, 0, false end
IsQuestCompletable    = function() return true end
GetNumQuestItems      = function() return 0 end
GetNumQuestRewards    = function() return 0 end
GetNumQuestChoices    = function() return 0 end
GetNumQuestSpellRewards = function() return 0 end
GetQuestMoneyToGet    = function() return 0 end
GetRewardMoney        = function() return 0 end
GetRewardXP           = function() return 0 end
GetRewardHonor        = function() return 0 end
GetRewardArenaPoints  = function() return 0 end
GetRewardTalents      = function() return 0 end
GetRewardSpell        = function() return nil end
GetSuggestedGroupSize = function() return 0 end
QuestGetAutoAccept    = function() return false end
"""


def check_bags_tile():
    """Bags reopened in one breath are still tiled, not stacked.

    ContainerFrame_GenerateFrame writes `bags[bagsShown + 1]`, anchors the
    whole list, and only then calls Show - and `bagsShown` is maintained by
    ContainerFrame_OnShow and ContainerFrame_OnHide. OpenAllBags hides every
    open bag and reopens it in one breath, so if either handler is late the
    count is stale for the entire sequence: three reopened bags write
    themselves over one index and the anchor pass sees a list with a name
    missing. Every bag but the first then keeps the position its XML gave it,
    which is the same position - and walking up to a vendor with bags already
    open stacked them on top of each other.

    Counts the list rather than reading positions, because the list is what
    the anchor pass walks and a wrong list is the fault. Three bags in, three
    names out, and each anchored to a different frame.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "bags reopened together are tiled rather than stacked"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    # The command the client actually sends, read out of the call site rather
    # than written again here - so putting OpenAllBags back would be run by
    # this check, and this check would fail.
    source = (ROOT / "src" / "ui" / "game_screen.cpp").read_text(errors="ignore")
    opener = re.search(r'kOpenBagsCommand\s*=\s*\n?\s*"([^"]+)"', source)
    if not opener:
        return False, what + " - kOpenBagsCommand is gone, so what the vendor " \
                             "sends is no longer what this checks"
    # Three chunks, not one. The fault needs a frame boundary between the bag
    # being opened and the vendor opening - which is the real situation, and
    # which is also when the deferred OnHide would have run. In a single chunk
    # both commands look identical and this check proves nothing.
    argv = [str(exe), str(data),
            "GetContainerNumSlots = function() return 16 end OpenBag(1)",
            opener.group(1),
            "local n = 0 "
            "for _ in ipairs(ContainerFrame1.bags) do n = n + 1 end "
            "local shown = 0 "
            "for i = 1, 13 do local f = _G['ContainerFrame'..i] "
            "  if f and f:IsShown() then shown = shown + 1 end end "
            "if n ~= shown then error('the bag list holds '..n..' names for '"
            "..shown..' open bags - the anchor pass walks that list, so the "
            "ones missing from it keep the position their XML gave them, which "
            "is the same position') end "
            # A stack is the same anchor *and* the same offsets. Anchoring two
            # bags to UIParent is not one: that is how a second column starts,
            # and those two differ by a column's width.
            "local seen = {} "
            "for _, name in ipairs(ContainerFrame1.bags) do "
            "  local point, rel, relPoint, x, y = _G[name]:GetPoint(1) "
            "  local key = tostring(point)..'|'..tostring(rel and rel:GetName() or '?') "
            "    ..'|'..tostring(relPoint)..'|'..tostring(x)..'|'..tostring(y) "
            "  if seen[key] then error('two bags share an anchor point exactly "
            "- they are drawn in the same place') end "
            "  seen[key] = true "
            "end"]
    try:
        out = subprocess.run(argv, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return False, what + " (timed out)"
    if out.returncode != 0:
        # The runner echoes the script it was given before running it, and
        # that echo contains the error text too; the line that matters is the
        # one Lua raised, which carries its chunk name.
        detail = next((ln.split(": ", 2)[-1].strip()
                       for ln in (out.stdout + out.stderr).splitlines()
                       if "script error" in ln), "")
        return False, what + (" - " + detail if detail else "")
    return True, what


def check_npc_dialogs_fill():
    """All four NPC dialogs put their text on screen.

    This is the reported bug - a parchment with working buttons and no text -
    and it had two independent causes, either of which alone reproduces it:
    the panel never ran its OnShow, so nothing was ever positioned; and a
    paragraph sized itself from its text instead of wrapping, so it ran out
    through the side of the frame that clips it.

    All four panels, because all four are the same idiom and only the detail
    one was ever measured. The vendor is deliberately absent: it was the one
    dialog that always worked, and it works by a different route.

    Three things per panel, since each can hold while the others fail: the
    string has text, it has height (a paragraph laid on one line reports the
    height of one line however much it holds), and it is visible.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "all four NPC dialogs fill themselves in"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    # Each panel with the binding that feeds it, because the event is fired
    # twice and what the second one must show is new text.
    #
    # Twice is the whole point. Opening a panel for the first time makes it
    # visible, and that is a change anything watching can see - so the first
    # fire works even with the rebuild broken. The second arrives with the
    # panel already open, which is the case FrameXML uses Hide();Show() for and
    # the only one that fails. A single fire passed this check with the fix
    # removed, which is how the shape of it was found.
    panels = [
        ("QUEST_GREETING", "GreetingText",             "GetGreetingText"),
        ("QUEST_DETAIL",   "QuestInfoDescriptionText", "GetQuestText"),
        ("QUEST_PROGRESS", "QuestProgressText",        "GetProgressText"),
        ("QUEST_COMPLETE", "QuestInfoRewardText",      "GetRewardText"),
    ]
    second = ("The second time this dialog opens it must say something else "
              "entirely, and it must wrap onto more than one line to say it.")
    for event, element, getter in panels:
        argv = [str(exe), str(data), NPC_DIALOG_DATA,
                "--fire:" + event, "--tick:2",
                f"local f = {element} "
                f"if not f or f == _G['QQNoSuchThing'] then "
                f"error('{event}: {element} does not exist') end "
                f"if not f:GetText() or f:GetText() == '' then "
                f"error('{event}: {element} has no text - the panel never "
                f"filled itself in') end",
                f"{getter} = function() return [[{second}]] end",
                "--fire:" + event, "--tick:2",
                f"local f = {element} "
                f"if f:GetText() ~= [[{second}]] then "
                f"error('{event}: {element} kept its first text when the "
                f"dialog opened again - the panel did not rebuild') end "
                f"if f:GetHeight() <= 0 then "
                f"error('{event}: {element} has no height') end "
                # Two lines at least. The text above is far too long to fit on
                # one at any of these widths, so a single line's height means it
                # was sized from its own text rather than wrapped inside its
                # box - which is the other cause of the same blank dialog, and
                # the one a height-above-zero test sails straight past.
                f"if f:GetHeight() < 25 then "
                f"error('{event}: {element} is one line tall holding text that "
                f"cannot fit on one - it was sized from its text instead of "
                f"wrapped inside its width') end "
                f"if not f:IsVisible() then "
                f"error('{event}: {element} is not visible') end"]
        try:
            out = subprocess.run(argv, capture_output=True, text=True, timeout=300)
        except subprocess.TimeoutExpired:
            return False, f"{what} ({event} timed out)"
        if out.returncode != 0:
            detail = next((ln.strip() for ln in
                           (out.stdout + out.stderr).splitlines()
                           if ln.startswith("   ") and event in ln), event)
            return False, what + " - " + detail
    return True, what


def check_nothing_unsized():
    """Nothing on a panel is on screen with no room to draw in.

    A region with no width or no height is not drawn, and nothing about it reads
    wrong from Lua: it is shown, it has its texture, every property answers
    correctly, and only the one number that decides whether any of it reaches
    the screen is missing. Sixteen tab highlights and a status icon were in that
    state.

    These three panels between them cover both ways it happened - art whose
    anchors size one axis and leave the other open, and a texture with one
    anchor and no size at all, which takes the dimensions of its own image.
    That last needs the assets, so this reports a skip rather than a pass when
    they are not there: a clean answer from a run that could not read a single
    texture would mean nothing.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "nothing on a panel is drawn with no room to draw in"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    for panel in ("CharacterFrame", "FriendsFrame", "MerchantFrame"):
        argv = [str(exe), str(data),
                f"local f = {panel} if f and f ~= _G['QQNoSuchThing'] then "
                f"ShowUIPanel(f) end",
                "--tick:3", "--unsized"]
        try:
            out = subprocess.run(argv, capture_output=True, text=True, timeout=300)
        except subprocess.TimeoutExpired:
            return False, f"{what} ({panel} timed out)"
        text = out.stdout + out.stderr
        if "texture sizes are unavailable" in text:
            return None, what + " (no assets)"
        m = re.search(r"^\s+(\d+) unsized, of (\d+) carrying", text, re.M)
        if not m:
            return False, f"{what} - {panel} reported no count at all"
        # The second number matters as much as the first: zero unsized is also
        # what "nothing on screen has anything to show" looks like.
        if int(m.group(2)) < 50:
            return False, (f"{what} - {panel} had only {m.group(2)} regions "
                           f"carrying anything, so a zero here proves nothing")
        if int(m.group(1)) != 0:
            names = [ln.strip() for ln in text.splitlines()
                     if ln.strip().startswith("unsized:")]
            return False, (f"{what} - {panel}: " +
                           "; ".join(names[:4]))
    return True, what


def check_panels_without_the_standin():
    """Open panels with a player, no stand-in, and draw them.

    Three things that had only ever been done separately. The stand-in makes an
    unknown global answer with a no-op, so anything leaning on one stays quiet;
    a player makes the panels that read UnitClass work at all; and drawing is
    where a whole class of fault lives and was unreachable until the harness
    could paint into a draw list.

    Together they found SetAuctionsTabShowing raising on the boolean the
    interface actually passes it - from AuctionFrame's OnShow, so the auction
    house raised the moment it opened, and again on every tab click. That is
    not a stand-in fault and was not hidden by one: it raised in ordinary runs
    too, and nothing had ever opened the panel to see it.

    A raise inside a handler is swallowed by the client, so this is the only
    way to see one. Skipped rather than passed without assets.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "panels open, click, draw and raise nothing with no stand-in"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    env = dict(os.environ, WOWEE_LUA_API_FALLBACK="0")
    for panel in ("AuctionFrame", "CharacterFrame", "MerchantFrame",
                  "SpellBookFrame", "QuestLogFrame"):
        # Clicked as well as opened. A handler only runs when something runs
        # it, and clicking through a panel is what loads the calendar - which
        # is where CalendarCanSendInvite was found missing.
        argv = [str(exe), str(data), "--player",
                f"local f = {panel} if f and f ~= _G['QQNoSuchThing'] then "
                f"ShowUIPanel(f) end",
                "--tick:3", CLICK_EVERYTHING, "--tick:2", "--draw"]
        try:
            out = subprocess.run(argv, capture_output=True, text=True,
                                 timeout=300, env=env)
        except subprocess.TimeoutExpired:
            return False, f"{what} ({panel} timed out)"
        raised = [ln.strip() for ln in (out.stdout + out.stderr).splitlines()
                  if re.match(r"^\s+\S.*:\d+:", ln)]
        if raised:
            return False, f"{what} - {panel}: {raised[0][:150]}"
    return True, what


def check_dialogs_without_the_standin():
    """The event-driven dialogs open, take a click and raise nothing.

    Panels are reached by opening them; dialogs are reached by an event, and
    they are where the reported faults keep landing. Same three conditions as
    the panel sweep - a player, no stand-in, a real draw - plus a click on
    everything visible, because a handler only runs when something runs it.

    PETITION_SHOW is deliberately absent. Fired with no petition stored,
    GetPetitionInfo answers nothing and PetitionFrame_Update raises on
    `for i=1, minSignatures`; but this client fires that event only after
    parsing and storing the charter, from both of the two places that send it.
    A harness that reaches a state the client cannot is worse than one that
    reaches less, and a permanent failure here would drown the real ones.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "the event-driven dialogs open, click and raise nothing"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    env = dict(os.environ, WOWEE_LUA_API_FALLBACK="0")
    for event in ("QUEST_GREETING", "QUEST_DETAIL", "QUEST_PROGRESS",
                  "QUEST_COMPLETE", "GOSSIP_SHOW", "MERCHANT_SHOW",
                  "LOOT_OPENED", "TRADE_SHOW", "TRAINER_SHOW"):
        argv = [str(exe), str(data), "--player", NPC_DIALOG_DATA,
                "--fire:" + event, "--tick:3", CLICK_EVERYTHING, "--tick:2",
                "--draw"]
        try:
            out = subprocess.run(argv, capture_output=True, text=True,
                                 timeout=300, env=env)
        except subprocess.TimeoutExpired:
            return False, f"{what} ({event} timed out)"
        raised = [ln.strip() for ln in (out.stdout + out.stderr).splitlines()
                  if re.match(r"^\s+\S.*:\d+:", ln)]
        if raised:
            return False, f"{what} - {event}: {raised[0][:150]}"
    return True, what


def check_tooltip_colour_arguments():
    """A tooltip colour that is not a number is a default, not an error.

    Blizzard writes `AddLine(ENCLOSED_MONEY, "", 1, 1, 1)` - an empty string
    where the red goes - at seven places: the mail's money and COD lines, the
    bag and paperdoll repair costs, the taxi map's "you are here", the pet
    action bar, and uiparent. luaL_optnumber takes a string it can convert and
    "" is not one, so every one of those raised.

    What that costs is out of all proportion to the argument: a raise inside
    OnEnter loses the whole tooltip, and the OnUpdate driving it is unhooked
    after five failures - so the tooltip dies for the session, silently.

    Not covered by the panel sweep, and worth saying why rather than assuming
    it is: MailItem1Button's OnEnter only reaches that line when the mail
    carries money, so with no mail behind it the hover walks straight past.
    Checked directly instead.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    what = "a tooltip colour that is not a number is taken as a default"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, what
    argv = [str(exe), str(data),
            # The exact shapes the interface uses.
            'GameTooltip:AddLine("Enclosed Money", "", 1, 1, 1)',
            'GameTooltip:AddDoubleLine("left", "right", "", 1, 1, "", 1, 1)',
            # And numbers still mean what they say, so this cannot pass by
            # ignoring the colours altogether.
            'GameTooltip:AddLine("coloured", 1, 0, 0)',
            'GameTooltip:AddDoubleLine("a", "b", 1, 0, 0, 0, 1, 0)']
    try:
        out = subprocess.run(argv, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return False, what + " (timed out)"
    if out.returncode == 0:
        return True, what
    detail = next((ln.strip() for ln in (out.stdout + out.stderr).splitlines()
                   if "AddLine" in ln and ":" in ln), "")
    return False, what + (" - " + detail[:150] if detail else "")


def check_without_the_standin():
    """Load the whole interface with the missing-API stand-in turned off.

    By default an unknown global answers with a stand-in rather than nil, so a
    file survives past a name nothing implements - and nothing says it was
    needed. With the stand-in off, anything the interface actually depends on
    raises and names itself.

    That property was earned one addon at a time and is lost silently: a new
    reference to something the client is supposed to create looks perfectly
    fine on the default run. This is the only check here that runs the
    interface rather than reading it, so it is also the only one that can see
    that.

    Skipped, not failed, when the runner has not been built -
    WOWEE_BUILD_FRAMEXML_RUN is off by default and most builds will not have
    it. A skip prints as a skip so it is never mistaken for a pass.
    """
    exe = ROOT / "build" / "bin" / "framexml_run"
    data = ROOT / "Data"
    if not exe.exists() or not (data / "interface").is_dir():
        return None, "the interface loads with no missing-API stand-in"
    env = dict(os.environ, WOWEE_LUA_API_FALLBACK="0")
    try:
        out = subprocess.run([str(exe), str(data)], capture_output=True,
                             text=True, timeout=300, env=env)
    except subprocess.TimeoutExpired:
        return False, "the interface loads with no missing-API stand-in (timed out)"
    text = out.stdout + out.stderr
    load = re.search(r"^== load: (\d+) error", text, re.M)
    addons = re.search(r"^== addons: (\d+) of \d+ load-on-demand failed", text, re.M)
    login = re.search(r"^== login events: (\d+) error", text, re.M)
    if not (load and addons and login):
        return False, ("the interface loads with no missing-API stand-in "
                       "(could not read the run's own report)")
    bad = int(load.group(1)) + int(addons.group(1)) + int(login.group(1))
    return bad == 0, ("the interface loads with no missing-API stand-in "
                      f"({load.group(1)} load, {addons.group(1)} addon, "
                      f"{login.group(1)} login)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--list", action="store_true",
                    help="print the ceilings and exit")
    ap.add_argument("--part", metavar="K/N",
                    help="run only part K of 0..N (0: the sweeps that write "
                         "into the tree); ctest runs the parts side by side")
    ap.add_argument("--verify-parts", type=int, metavar="N",
                    help="show that the parts of N together are the whole guard")
    args = ap.parse_args()

    if args.verify_parts:
        return verify_parts(args.verify_parts)
    mine = set(units())
    if args.part:
        k, n = (int(x) for x in args.part.split("/"))
        if not 0 <= k <= n:
            ap.error("--part K/N wants 0 <= K <= N")
        mine = {u for u, home in parts(n).items() if home == k}
        print(f"part {k}/{n}: {len(mine)} of {len(units())} sweeps\n")
        # Each part its own runner config: one root for the runs of one part,
        # which run one after another, as the whole guard's did.
        if _OWN_CONFIG_ROOT:
            os.environ["WOWEE_CONFIG_ROOT"] = str(ROOT / f"logs/sweep_guard_config_part{k}")

    if args.list:
        for tool, _, ceiling, what in CHECKS:
            print(f"  {ceiling:>3}  {what}   [{tool}]")
        for tool, _, what in SENTENCES:
            print(f"    -  {what}   [{tool}]")
        return 0

    # One run per tool, shared by its checks.
    outputs = {}
    for tool, *_ in CHECKS:
        if tool in mine:
            outputs.setdefault(tool, None)
    for tool, *_ in SENTENCES:
        if tool in mine:
            outputs.setdefault(tool, None)
    skipped = {}
    for tool in outputs:
        absent = missing_input(tool)
        if absent:
            skipped[tool] = absent
            continue
        outputs[tool] = run(tool)

    failures = []
    for tool, pattern, ceiling, what in CHECKS:
        if tool not in mine:
            continue
        if tool in skipped:
            print(f"  skip    -       {what} (no {skipped[tool]})")
            continue
        m = re.search(pattern, outputs[tool], re.M)
        if not m:
            failures.append(f"{tool}: could not read its own count for "
                            f"'{what}' - the report's shape changed, which "
                            f"makes this guard silently useless")
            continue
        found = int(m.group(1))
        status = "ok " if found <= ceiling else "OVER"
        print(f"  {status}  {found:>3} / {ceiling:<3}  {what}")
        if found > ceiling:
            failures.append(f"{tool}: {found} {what}, ceiling is {ceiling}")

    for tool, sentence, what in SENTENCES:
        if tool not in mine:
            continue
        if tool in skipped:
            print(f"  skip    -       {what} (no {skipped[tool]})")
            continue
        clean = sentence in outputs[tool]
        print(f"  {'ok ' if clean else 'OVER'}    -       {what}")
        if not clean:
            failures.append(f"{tool}: {what}")

    # Every sweep must say what it looked at, not only what it found.
    #
    # A sweep pinned at zero whose whole output is the digit zero cannot be
    # told apart from one whose matcher has stopped recognising its subject:
    # both print "0 ...", and this reads both as a pass. That is not
    # hypothetical - posix_only_check could not see std::localtime for as long
    # as it existed, and dead_symbol_check counted a name in a comment as a
    # call. Neither showed up here.
    #
    # The rule is only that a positive number appears somewhere in the output.
    # It costs nothing - these runs are already cached above - and it makes a
    # new sweep say how much it examined, which is the number that goes to zero
    # when the sweep goes blind.
    blind = []
    for tool in sorted(outputs):
        if tool in skipped or tool in SELF_CANARYING:
            continue
        if not any(int(n) > 0 for n in re.findall(r"\b(\d+)\b", STDOUT.get(tool, ""))):
            blind.append(tool)
    print(f"  {'ok ' if not blind else 'OVER'}  {len(blind):>3} / 0    "
          f"sweeps reporting nothing they looked at")
    for tool in blind:
        failures.append(f"{tool}: reports no population, so a matcher that has "
                        f"gone blind reads exactly like a clean tree")

    for ok, what in () if FRAMEXML_RUN not in mine else (
                     check_without_the_standin(), check_rebuild_idiom(),
                     check_paragraph_wrapping(), check_binding_dispatch(),
                     check_npc_dialogs_fill(), check_bags_tile(),
                     check_nothing_unsized(),
                     check_panels_without_the_standin(),
                     check_dialogs_without_the_standin(),
                     check_removed_controls_are_gone(),
                     check_tooltip_colour_arguments()):
        if ok is None:
            print(f"  skip    -       {what} (framexml_run not built)")
            continue
        print(f"  {'ok ' if ok else 'OVER'}    -       {what}")
        if not ok:
            failures.append(f"framexml_run: {what}")

    if failures:
        print(f"\n{len(failures)} sweep(s) worse than the pinned ceiling:\n")
        for f in failures:
            print(f"  {f}")
        print("\nEach of these is a fault that raises nothing and fails no "
              "other test.\nFix it, or move the ceiling deliberately and say "
              "why in the commit.")
        return 1

    print("\nEvery sweep at or under its ceiling.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
