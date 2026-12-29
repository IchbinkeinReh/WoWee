# Unit test infrastructure using Catch2 v3 (amalgamated)

# Catch2 amalgamated, with a main of our own (catch_main.cpp) that keeps a
# test started by hand out of the player's folders.
add_library(catch2_main STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/catch_main.cpp
)
target_include_directories(catch2_main PUBLIC
    ${CMAKE_SOURCE_DIR}/extern/catch2
)
target_include_directories(catch2_main PRIVATE ${CMAKE_SOURCE_DIR}/include)
# Catch2 v3 needs C++17 minimum
target_compile_features(catch2_main PUBLIC cxx_std_17)

# ── ASAN / UBSan propagation ────────────────────────────────
# Collect all test target names so we can apply sanitizer flags at the end.
set(ALL_TEST_TARGETS "")

# Helper: register a test target for ASAN/UBSan if enabled.
# Also links Winsock on Windows: several tests pull in networking sources
# (auth, socket code) whose symbols live in ws2_32 there rather than libc.
# Linking it for every test keeps a new test from breaking the Windows build.
macro(register_test_target _target)
    # A global property, not a list variable. This macro is called both at file
    # scope and from inside wowee_add_test, which is a function -- and
    # list(APPEND) inside a function writes to that function's scope and is
    # discarded on return. Every test registered through wowee_add_test was
    # therefore missing from the list: 79 of ~144 targets were in it, and the
    # sanitizer loop that walks it silently skipped the rest.
    set_property(GLOBAL APPEND PROPERTY WOWEE_ALL_TEST_TARGETS ${_target})
    if(WIN32)
        target_link_libraries(${_target} PRIVATE ws2_32)
    endif()
endmacro()

# Shared source files used across multiple tests: see wowee_test_common below,
# defined once TEST_INCLUDE_DIRS exists.

# Include directories matching the main target
# GLM, resolved the three ways find_package can present it.
#
# It is not vendored: it comes from find_package(glm QUIET), and its include
# path arrives with the imported target rather than through any directory this
# file lists. Three shapes exist in the wild - GLM 1.0 exposes the headers as
# glm::glm-header-only and may build glm::glm as a real library beside it, and
# some distributions provide neither target, only GLM_INCLUDE_DIRS. A target
# that asks for glm::glm alone gets nothing in the third case and fails on
# glm/glm.hpp.
#
# Linux has a system copy under /usr/include and compiles either way, so this
# only ever shows up somewhere else - which is what makes it easy to leave
# broken. The main target and the editor have walked all three branches since
# they were written; this is the same ladder, once, for the tests.
function(wowee_test_link_glm target)
    if(TARGET glm::glm-header-only)
        target_link_libraries(${target} PRIVATE glm::glm-header-only)
    elseif(TARGET glm::glm)
        target_link_libraries(${target} PRIVATE glm::glm)
    elseif(glm_FOUND)
        target_include_directories(${target} PRIVATE ${GLM_INCLUDE_DIRS})
    endif()
endfunction()

set(TEST_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src
)
set(TEST_SYSTEM_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/extern
)

# Shared sources every test may opt into, compiled once.
#
# These used to be a plain source list spliced into each test's add_executable,
# which meant one object file per test that asked for it: logger.cpp alone was
# compiled 112 times in a clean build. An OBJECT library builds it once and the
# generator expression below splices the same object into each executable, so
# every existing ${TEST_COMMON_SOURCES} call site keeps working untouched.
#
# It stays a source-list-shaped variable rather than a link library on purpose.
# The opt-in property the wowee_add_test comment relies on - that a test which
# does not ask for the logger fails to link if its subject starts using one -
# only survives while omitting the variable omits the symbols.
add_library(wowee_test_common OBJECT
    ${CMAKE_SOURCE_DIR}/src/core/logger.cpp
)
target_include_directories(wowee_test_common PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(wowee_test_common SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_compile_features(wowee_test_common PRIVATE cxx_std_20)
set(TEST_COMMON_SOURCES $<TARGET_OBJECTS:wowee_test_common>)

# Helper: a test executable with the scaffolding every one of them wants.
#
# Each test was registered by hand in nine lines of which six never varied:
# the two include-directory calls, catch2_main, glm, add_test and
# register_test_target. Copying one block to make the next is how a test came
# to link sources it did not need and how another came to miss its own.
#
# Sources are passed in full and nothing is added: several tests deliberately
# do not link TEST_COMMON_SOURCES, because a pure-domain header that starts
# using the logger should fail to link in its standalone test rather than
# quietly work. Adding it for everyone would remove that.
#
# The ctest name is the target with "test_" stripped, which is what every block
# already wrote by hand.
#
#   wowee_add_test(test_foo SOURCES test_foo.cpp ${TEST_COMMON_SOURCES})
#
# Tests that also need SDL3, OpenSSL or Vulkan keep their own block: the link
# set is the interesting part of those.
# What core/tls_trust.cpp links beyond OpenSSL: the system's root store on
# Windows, the system's trust decision on Apple platforms.
function(wowee_test_link_tls_trust target)
    if(WIN32)
        target_link_libraries(${target} PRIVATE crypt32)
    endif()
    if(APPLE)
        target_sources(${target} PRIVATE ${CMAKE_SOURCE_DIR}/src/core/tls_trust_apple.cpp)
        target_link_libraries(${target} PRIVATE "-framework CoreFoundation" "-framework Security")
    endif()
endfunction()

function(wowee_add_test target)
    cmake_parse_arguments(ARG "" "" "SOURCES" ${ARGN})
    add_executable(${target} ${ARG_SOURCES})
    target_include_directories(${target} PRIVATE ${TEST_INCLUDE_DIRS})
    target_include_directories(${target} SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_link_libraries(${target} PRIVATE catch2_main)
    wowee_test_link_glm(${target})
    string(REGEX REPLACE "^test_" "" _name ${target})
    add_test(NAME ${_name} COMMAND ${target})
    register_test_target(${target})
endfunction()

# The packet layer, and what a test of it links.
#
# Sixteen tests named these thirteen sources and these five libraries one by
# one - the parsers pull in the rest of the layer through their shared base, so
# a test of any one packet needs all of it. Copying a neighbouring block to
# make a new one is how the guild roster test came to name the character-list
# test's sources, and it is the whole reason both of them are written out at
# all.
set(TEST_PACKET_SOURCES
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
    ${CMAKE_SOURCE_DIR}/src/game/character.cpp
    ${CMAKE_SOURCE_DIR}/src/game/expansion_profile.cpp
    ${CMAKE_SOURCE_DIR}/src/game/opcode_table.cpp
    ${CMAKE_SOURCE_DIR}/src/game/packet_parsers_classic.cpp
    ${CMAKE_SOURCE_DIR}/src/game/packet_parsers_tbc.cpp
    ${CMAKE_SOURCE_DIR}/src/game/spline_packet.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets_economy.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets_entity.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets_social.cpp
    ${CMAKE_SOURCE_DIR}/src/game/world_packets_world.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)

# A test of the packet layer: its own source, the common set, the layer, and
# the libraries the layer drags in.
function(wowee_add_packet_test target)
    cmake_parse_arguments(ARG "" "" "SOURCES" ${ARGN})
    add_executable(${target} ${target}.cpp ${TEST_COMMON_SOURCES}
                             ${TEST_PACKET_SOURCES} ${ARG_SOURCES})
    target_include_directories(${target} PRIVATE ${TEST_INCLUDE_DIRS})
    target_include_directories(${target} SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_link_libraries(${target} PRIVATE catch2_main SDL3::SDL3 ZLIB::ZLIB
                                            OpenSSL::SSL OpenSSL::Crypto)
    wowee_test_link_glm(${target})
    if(TARGET Vulkan::Vulkan)
        target_link_libraries(${target} PRIVATE Vulkan::Vulkan)
    endif()
    string(REGEX REPLACE "^test_" "" _name ${target})
    add_test(NAME ${_name} COMMAND ${target})
    register_test_target(${target})
endfunction()



# What a vendor sell asks for. Header-only arithmetic, no game state.
wowee_add_test(test_sell_count
    SOURCES test_sell_count.cpp)

# An item's stat and resistance lines in the interface's words. Header-only.
wowee_add_test(test_item_stat_text
    SOURCES test_item_stat_text.cpp)

# An heirloom's stat budget, armour, damage and spell power out of one
# ScalingStatValues row. Header-only.
wowee_add_test(test_heirloom_scaling
    SOURCES test_heirloom_scaling.cpp)

# What the client picks from a template: the uniqueness line, the item level
# line's classes, a glyph's kind, a set's piece total. Header-only.
wowee_add_test(test_item_tooltip_rules
    SOURCES test_item_tooltip_rules.cpp)

# An item's requirements as the tooltip reds them and the merchant's isUsable.
# Header-only.
wowee_add_test(test_item_requirements
    SOURCES test_item_requirements.cpp)

# UnitLevel's skull: hostile and ten above, or a boss. Header-only.
wowee_add_test(test_unit_level_display
    SOURCES test_unit_level_display.cpp)

# This client's own chat lines in both languages: German for a deDE client,
# English for any other.
wowee_add_test(test_own_chat_text
    SOURCES test_own_chat_text.cpp
            ${CMAKE_SOURCE_DIR}/src/ui/chat/own_chat_text.cpp)

# /gps: the client's position as a `.go xyz` line. Header-only formatting.
wowee_add_test(test_client_gps
    SOURCES test_client_gps.cpp)

# /timewarp: the drawn time of day run through in-game days in a few
# seconds. Header-only.
wowee_add_test(test_time_warp
    SOURCES test_time_warp.cpp)

# The combat log as the client keeps it: the unit flags, each
# subevent's arguments, the store's order, retention and walk, and
# CombatLogAddFilter's matching. No game state.
wowee_add_test(test_combat_log
    SOURCES test_combat_log.cpp ${CMAKE_SOURCE_DIR}/src/game/combat_log.cpp)

# A chat line as LoggingChat writes it to WoWChatLog.txt: the channel, the
# type's header, the language, the text made plain. Header-only.
wowee_add_test(test_chat_log
    SOURCES test_chat_log.cpp)

# An outgoing line's %t/%f tokens and drunk slurring. Header-only.
wowee_add_test(test_chat_outgoing
    SOURCES test_chat_outgoing.cpp)

# A chat bubble's lifetime by its words and its fades. Header-only.
wowee_add_test(test_chat_bubble_timing
    SOURCES test_chat_bubble_timing.cpp)

# A ranged spell's visual completed from the ranged weapon's.
wowee_add_test(test_spell_visual_merge
    SOURCES test_spell_visual_merge.cpp)
# Which chat lines get a bubble, and from how far.
wowee_add_test(test_chat_bubble_rule
    SOURCES test_chat_bubble_rule.cpp)

# The gossip greeting option shown, by probability and gender. Header-only.
wowee_add_test(test_npc_text
    SOURCES test_npc_text.cpp)

# The arena opponent roster: slots, pets beside their
# owners, and ARENA_OPPONENT_UPDATE's words. Header-only.
wowee_add_test(test_arena_opponents
    SOURCES test_arena_opponents.cpp)

# The mouseover picked while the cursor is off. Header-only.
wowee_add_test(test_soft_interact
    SOURCES test_soft_interact.cpp)
# A group member's pet, the unit partypetN and raidpetN name. Header-only.
wowee_add_test(test_group_member_pet
    SOURCES test_group_member_pet.cpp)

# UNIT_COMBAT's flag and action words. Header-only.
wowee_add_test(test_unit_combat
    SOURCES test_unit_combat.cpp)

# The experience line's wording. Header-only.
wowee_add_test(test_xp_gain_line
    SOURCES test_xp_gain_line.cpp)
# The macro and item icon lists. Header-only.
wowee_add_test(test_macro_icon_lists
    SOURCES test_macro_icon_lists.cpp)

# The tabard designer's design (game/tabard_design.hpp): cycling, the start,
# the save's refusals and answer, the files. Header-only.
wowee_add_test(test_tabard_design
    SOURCES test_tabard_design.cpp)

# SMSG_AUCTION_LIST_PENDING_SALES's mails as owner list rows
# (game/auction_pending_sales.hpp).
wowee_add_packet_test(test_auction_pending_sales)

# The world state frame's lines from WorldStateUI.dbc
# (game/world_state_ui.hpp). Header-only.
wowee_add_test(test_world_state_ui
    SOURCES test_world_state_ui.cpp)

# Stock-style hill climbing regression test. Run directly with:
#   cmake --build build --target test_hill_climbing && ctest --test-dir build -R hill_climbing
wowee_add_test(test_hill_climbing
    SOURCES test_movement_limits.cpp)

# ── test_tooltip_setter_rules ───────────────────────────────
# What a GameTooltip setter builds, and so which OnTooltipSet* script it ends
# with: SetTradeSkillItem's item, spell or reagent, the count it prices, the
# item a trade spell's tooltip ends with, what an action-bar macro is hovered to
# and the aura filter. Header-only.
wowee_add_test(test_tooltip_setter_rules
    SOURCES test_tooltip_setter_rules.cpp)

# ── test_spell_description_eval ─────────────────────────────
# The expression language spell descriptions are written in. Sinister Strike's
# tooltip read "percent>% of your normal weapon damage" because nothing read
# SpellDescriptionVariables.dbc and the formatter had no branch for "$<".
wowee_add_test(test_spell_description_eval
    SOURCES test_spell_description_eval.cpp
            ${CMAKE_SOURCE_DIR}/src/game/spell_description_eval.cpp
            ${CMAKE_SOURCE_DIR}/src/ui/plural_escape.cpp)

# ── test_app_lifecycle ──────────────────────────────────────
# What the client decides when Android sends it to the background and back,
# and when the on-screen keyboard closes under the chat box. Neither event can
# be produced here; the decisions can.
wowee_add_test(test_app_lifecycle
    SOURCES test_app_lifecycle.cpp
            ${CMAKE_SOURCE_DIR}/src/ui/android_ime.cpp
            ${TEST_COMMON_SOURCES})

# ── test_device_recovery ───────────────────────────────────
# What the client decides when the driver says the Vulkan device is lost:
# rebuild it, wait for a window to build it on, or give up. No device can be
# lost here; the decisions can be made.
wowee_add_test(test_device_recovery
    SOURCES test_device_recovery.cpp
            ${TEST_COMMON_SOURCES})

# ── test_asset_inventory ────────────────────────────────────
# What is installed and whether it can be used. The client used to start with
# nothing extracted and fail far from the cause, never saying there were no
# assets or where it had looked. Cheap on purpose: the extraction manifest is
# thirty megabytes and nothing here parses it.
wowee_add_test(test_asset_inventory
    SOURCES test_asset_inventory.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/asset_inventory.cpp)

# ── test_original_client_login ──────────────────────────────
# What the installed client's Config.wtf and realmlist.wtf say, read the way
# the client reads them, for the drop-in login screen's account and server.
wowee_add_test(test_original_client_login
    SOURCES test_original_client_login.cpp
            ${CMAKE_SOURCE_DIR}/src/core/original_client_login.cpp)

# ── test_data_paths ─────────────────────────────────────────
# Where the assets go, which the client and the asset manager have to agree on
# and did not: one looked in a macOS-only place, the other wrote beside the
# terminal's working directory. Also what counts as installed, since the
# manifest is written last and a folder without one is a run that stopped.
wowee_add_test(test_data_paths
    SOURCES test_data_paths.cpp)

# ── test_data_prompt ────────────────────────────────────────
# When the client asks where the game data is: the phones have no screen in
# front of the client, so the client asks itself.
wowee_add_test(test_data_prompt
    SOURCES test_data_prompt.cpp)

# ── test_gpu_park ────────────────────────────────────────────
# GPU submits held while the app is in the background (iOS loses the device).
wowee_add_test(test_gpu_park
    SOURCES test_gpu_park.cpp)

# ── test_frame_gpu_ledger ────────────────────────────────────
# What a frame handed the GPU, the phone's per-frame upload cap and the
# slowest step of a slow stage (U25, the iOS device loss after a 0.8 s frame).
wowee_add_test(test_frame_gpu_ledger
    SOURCES test_frame_gpu_ledger.cpp)

# ── test_background_release ─────────────────────────────────
# The old map's CPU data freed on the release worker, not in front of the
# loading screen (V650: CharacterRenderer::clear, the terrain soft reset).
wowee_add_test(test_background_release
    SOURCES test_background_release.cpp)

# ── test_log_privacy ────────────────────────────────────────
# The home directory, and with it the account name, written as ~ in the log.
# The account name kept out of the auth packets' log lines too.
wowee_add_packet_test(test_log_privacy
    SOURCES ${CMAKE_SOURCE_DIR}/src/auth/auth_packets.cpp
            ${CMAKE_SOURCE_DIR}/src/auth/auth_opcodes.cpp
            ${CMAKE_SOURCE_DIR}/src/auth/big_num.cpp
            ${CMAKE_SOURCE_DIR}/src/auth/srp.cpp)

# ── test_asset_profiles ─────────────────────────────────────
# The asset sets on offer. Pinned because the upgrades used to be written per
# base and so were only ever offered on Wrath, and because the plan's ordering
# is load-bearing: an upscale before the models arrive sharpens nothing.
wowee_add_test(test_asset_profiles
    SOURCES test_asset_profiles.cpp
            ${CMAKE_SOURCE_DIR}/tools/asset_manager/profiles.cpp)
target_include_directories(test_asset_profiles PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/asset_manager)

# ── test_asset_pack ─────────────────────────────────────────
# A pack is a file people send each other, so its reader is handed archives
# nobody here wrote. The round trip is checked, and so is the refusal: a zip
# entry names where its own contents land, and "../.." is a name.
wowee_add_test(test_asset_pack
    SOURCES test_asset_pack.cpp
            ${CMAKE_SOURCE_DIR}/tools/asset_manager/pack.cpp)
target_include_directories(test_asset_pack PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/asset_manager)
target_link_libraries(test_asset_pack PRIVATE ZLIB::ZLIB)

# ── test_model_import ───────────────────────────────────────
# The pass that brings a later client's models into this one's format. It once
# matched the name inside a model against the name of the file it would replace
# and converted nothing at all, so the path matching is pinned here along with
# every refusal - a model written without its skin or its textures is worse than
# the one it replaced.
wowee_add_test(test_model_import
    SOURCES test_model_import.cpp
            ${CMAKE_SOURCE_DIR}/tools/asset_manager/model_import.cpp)
target_include_directories(test_model_import PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/asset_manager)

# ── test_cli_catalog_paths ──────────────────────────────────
# Working a catalog's base name back out of a path the user typed. Pure header
# in tools/editor, so the test reaches into that directory for it.
add_executable(test_cli_catalog_paths test_cli_catalog_paths.cpp ${TEST_COMMON_SOURCES})
target_include_directories(test_cli_catalog_paths PRIVATE
    ${TEST_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/tools/editor)
target_include_directories(test_cli_catalog_paths SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_cli_catalog_paths PRIVATE catch2_main)
add_test(NAME cli_catalog_paths COMMAND test_cli_catalog_paths)
register_test_target(test_cli_catalog_paths)

# ── test_shared_rules ───────────────────────────────────────
# The rules this codebase collapsed out of many copies into one. A rule with a
# single home is a rule one mistake breaks everywhere, so the cases that were
# actually wrong in one of the copies are pinned here.
# Pure rules only - the item texture paths and the settings vocabulary are
# header-only, and skinPathForM2 comes from m2_loader, which knows nothing about
# where bytes come from.
wowee_add_test(test_shared_rules
    SOURCES test_shared_rules.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
            ${TEST_COMMON_SOURCES})

# ── test_geoset_rules ────────────────────────────────────────
# Choosing a geoset when the model lacks the one asked for. Pure header, so the
# test needs nothing but Catch.
add_executable(test_geoset_rules test_geoset_rules.cpp ${TEST_COMMON_SOURCES})
target_include_directories(test_geoset_rules PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_geoset_rules SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_geoset_rules PRIVATE catch2_main)
add_test(NAME geoset_rules COMMAND test_geoset_rules)
register_test_target(test_geoset_rules)

# ── test_framexml ───────────────────────────────────────────
add_executable(test_framexml
    test_framexml.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/xml_parser.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/framexml_emitter.cpp
)
target_include_directories(test_framexml PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_framexml SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_framexml PRIVATE catch2_main lua51)
add_test(NAME framexml COMMAND test_framexml)
register_test_target(test_framexml)

# ── test_framexml_takeover ──────────────────────────────────
# Which interface draws what in the configuration a run actually gets. The
# transition's state is "FrameXML draws all of it", and that rested on a list
# of forty-nine names and a grouping rule agreeing about fifty-two elements,
# in a file where either can be edited alone. An element falling out is not an
# error - this client just draws its own version again.
add_executable(test_framexml_takeover
    test_framexml_takeover.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/framexml_takeover.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_framexml_takeover PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_framexml_takeover SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_framexml_takeover PRIVATE catch2_main)
add_test(NAME framexml_takeover COMMAND test_framexml_takeover)
register_test_target(test_framexml_takeover)

# ── test_lua_handler_globals ────────────────────────────────
# The pre-3.0 handler globals, which are a pure function of the Lua stack and
# so need no game, window or interface - while the fault they prevent is the
# largest one this client can have: `this` nil on the first line of every
# OnLoad in a 1.12 interface, so every frame it declares reaches the screen at
# once and none of them where it belongs.
add_executable(test_lua_handler_globals
    test_lua_handler_globals.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_handler_globals.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_taint.cpp
)
target_include_directories(test_lua_handler_globals PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_handler_globals SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_handler_globals PRIVATE catch2_main lua51)
wowee_test_link_glm(test_lua_handler_globals)
add_test(NAME lua_handler_globals COMMAND test_lua_handler_globals)
register_test_target(test_lua_handler_globals)

# ── test_object_type ────────────────────────────────────────
# IsObjectType's class chains, header-only.
add_executable(test_object_type test_object_type.cpp)
target_include_directories(test_object_type PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_object_type SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_object_type PRIVATE catch2_main)
add_test(NAME object_type COMMAND test_object_type)
register_test_target(test_object_type)

# ── test_missile_motion ─────────────────────────────────────
# SpellMissileMotion.dbc's scripts as the client runs them: the chunk, the call,
# and what the outputs do to the drawn place, the model and the speed. A Lua
# state of its own.
add_executable(test_missile_motion
    test_missile_motion.cpp
    ${CMAKE_SOURCE_DIR}/src/rendering/missile_motion.cpp
)
target_include_directories(test_missile_motion PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_missile_motion SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_missile_motion PRIVATE catch2_main lua51)
wowee_test_link_glm(test_missile_motion)
add_test(NAME missile_motion COMMAND test_missile_motion)
register_test_target(test_missile_motion)

# ── test_lua_taint ──────────────────────────────────────────
# The client's add-on protection: the taint the patched Lua core carries on
# every value, the bracket around every call into Lua, and the client's rules
# for what insecure code is refused - all of it a function of a bare Lua state.
add_executable(test_lua_taint
    test_lua_taint.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_taint.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_handler_globals.cpp
)
target_include_directories(test_lua_taint PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_taint SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_taint PRIVATE catch2_main lua51)
wowee_test_link_glm(test_lua_taint)
add_test(NAME lua_taint COMMAND test_lua_taint)
register_test_target(test_lua_taint)

# ── test_lua_generic_for ────────────────────────────────────
# `for k, v in t do` over a plain table - the Lua 5.0 form 1.12's FrameXML is
# written in. It raised on the vendored 5.1, and raising while a file is read
# takes the whole file with it: six of FrameXML's died on this one construct,
# the player, target and party frames among them.
add_executable(test_lua_generic_for
    test_lua_generic_for.cpp
)
target_include_directories(test_lua_generic_for PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_generic_for SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_generic_for PRIVATE catch2_main lua51)
wowee_test_link_glm(test_lua_generic_for)
add_test(NAME lua_generic_for COMMAND test_lua_generic_for)
register_test_target(test_lua_generic_for)

# ── test_lua_arg_coercion ───────────────────────────────────
# The lenient numeric argument, which is a pure function of the Lua stack and
# so needs no game, window or interface - while the fault it prevents is
# invisible at every other level: a raise inside a click handler is swallowed,
# so an auction search that never sent looked exactly like one that found
# nothing.
add_executable(test_lua_arg_coercion
    test_lua_arg_coercion.cpp
)
target_include_directories(test_lua_arg_coercion PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_arg_coercion SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_arg_coercion PRIVATE catch2_main lua51)
wowee_test_link_glm(test_lua_arg_coercion)
add_test(NAME lua_arg_coercion COMMAND test_lua_arg_coercion)
register_test_target(test_lua_arg_coercion)

# ── framexml_emit ────────────────────────────────────────────
# Not a test: a one-file dump of what the emitter produces, for answering
# questions about emitted Lua without starting the client.
add_executable(framexml_emit
    ${CMAKE_SOURCE_DIR}/tools/framexml_emit.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/framexml_emitter.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/xml_parser.cpp
)
target_include_directories(framexml_emit PRIVATE ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_include_directories(framexml_emit SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(framexml_emit PRIVATE lua51)

# ── test_settings_schema_consistency ─────────────────────────
# Three readers build controls out of the schema and none can notice a row that
# contradicts itself. A dropdown whose range says three entries while its
# labels name two offers two and writes indices the labels cannot name.
add_executable(test_settings_schema_consistency
    test_settings_schema_consistency.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_settings_schema_consistency PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_settings_schema_consistency SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_settings_schema_consistency PRIVATE catch2_main)
# Its water tessellation row check includes water_tessellation.hpp, which reaches glm.
wowee_test_link_glm(test_settings_schema_consistency)
add_test(NAME settings_schema_consistency COMMAND test_settings_schema_consistency)
register_test_target(test_settings_schema_consistency)

# ── test_settings_i18n ───────────────────────────────────────
# Every row of the schema in German, so a German client does not show the
# settings this client adds in English beside the game's own German options.
add_executable(test_settings_i18n
    test_settings_i18n.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_i18n.cpp
)
target_include_directories(test_settings_i18n PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_settings_i18n SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_settings_i18n PRIVATE catch2_main)
add_test(NAME settings_i18n COMMAND test_settings_i18n)
register_test_target(test_settings_i18n)

# ── test_settings_panel_layout ───────────────────────────────
# The options panels are generated from the schema by Lua, and nothing else
# checks the arithmetic between them. A control laid out past the bottom of a
# panel registers, refreshes and answers correctly - it is just not on screen.
add_executable(test_settings_panel_layout
    test_settings_panel_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_settings_panel_layout PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_settings_panel_layout SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_settings_panel_layout PRIVATE catch2_main)
add_test(NAME settings_panel_layout COMMAND test_settings_panel_layout)
register_test_target(test_settings_panel_layout)

# ── test_addon_lua_snippets ──────────────────────────────────
# The Lua this client injects into the interface lives as C++ string literals,
# which nothing compiles until the client runs - and a syntax error there is a
# false from executeString and a line in a warning-only log. This asks Lua
# whether they parse.
add_executable(test_addon_lua_snippets
    test_addon_lua_snippets.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_addon_lua_snippets PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_addon_lua_snippets SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_addon_lua_snippets PRIVATE catch2_main lua51)
add_test(NAME addon_lua_snippets COMMAND test_addon_lua_snippets)
register_test_target(test_addon_lua_snippets)

# ── test_drunk_sway ─────────────────────────────────────────
wowee_add_test(test_drunk_sway
    SOURCES test_drunk_sway.cpp)

# ── test_cooldown_sweep ─────────────────────────────────────
wowee_add_test(test_cooldown_sweep
    SOURCES test_cooldown_sweep.cpp)

# ── test_saved_variables ─────────────────────────────────────
add_executable(test_saved_variables
    test_saved_variables.cpp
)
target_include_directories(test_saved_variables PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_saved_variables SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_saved_variables PRIVATE catch2_main lua51)
add_test(NAME saved_variables COMMAND test_saved_variables)
register_test_target(test_saved_variables)

# ── test_stream_time ─────────────────────────────────────────
# miniaudio's engine without a device, a decoder or anything of the system's.
add_executable(test_stream_time
    test_stream_time.cpp
)
target_include_directories(test_stream_time PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_stream_time SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern)
find_package(Threads REQUIRED)
target_link_libraries(test_stream_time PRIVATE catch2_main Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX AND NOT APPLE)
    target_link_libraries(test_stream_time PRIVATE m)
endif()
add_test(NAME stream_time COMMAND test_stream_time)
register_test_target(test_stream_time)

# ── test_frame_attributes ────────────────────────────────────
add_executable(test_frame_attributes
    test_frame_attributes.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_frame_attributes.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_std_libs.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_taint.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_frame_attributes PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_frame_attributes SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_frame_attributes PRIVATE catch2_main lua51)
add_test(NAME frame_attributes COMMAND test_frame_attributes)
register_test_target(test_frame_attributes)

# ── test_frame_handle ────────────────────────────────────────
add_executable(test_frame_handle
    test_frame_handle.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_frame_handle.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_std_libs.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_taint.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_frame_handle PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_frame_handle SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_frame_handle PRIVATE catch2_main lua51)
add_test(NAME frame_handle COMMAND test_frame_handle)
register_test_target(test_frame_handle)

# ── test_unit_token ──────────────────────────────────────────
add_executable(test_unit_token
    test_unit_token.cpp
)
target_include_directories(test_unit_token PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_unit_token SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_unit_token PRIVATE catch2_main)
add_test(NAME unit_token COMMAND test_unit_token)
register_test_target(test_unit_token)

# ── test_green_range ─────────────────────────────────────────
add_executable(test_green_range
    test_green_range.cpp
)
target_include_directories(test_green_range PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_green_range SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_green_range PRIVATE catch2_main)
add_test(NAME green_range COMMAND test_green_range)
register_test_target(test_green_range)

# ── test_lua_std_libs ────────────────────────────────────────
# The Lua libraries the interface has, against the client's own tables.
add_executable(test_lua_std_libs
    test_lua_std_libs.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_std_libs.cpp
    ${CMAKE_SOURCE_DIR}/src/addons/lua_arg_guard.cpp
)
target_include_directories(test_lua_std_libs PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_std_libs SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_std_libs PRIVATE catch2_main lua51)
add_test(NAME lua_std_libs COMMAND test_lua_std_libs)
register_test_target(test_lua_std_libs)

# ── test_unit_aura_call ─────────────────────────────────────
# The UnitAura call GameTooltip:SetUnitAura makes. With no filter its missing
# slot read as UnitAura itself, so SetUnitAura("player", 1) built nothing.
add_executable(test_unit_aura_call
    test_unit_aura_call.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_unit_aura_call PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_unit_aura_call SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_unit_aura_call PRIVATE catch2_main lua51)
add_test(NAME unit_aura_call COMMAND test_unit_aura_call)
register_test_target(test_unit_aura_call)

# ── framexml_compiles ───────────────────────────────────────
# Not a unit test: it emits every real FrameXML file and asks Lua itself
# whether the result compiles, and whether every method the emitted code calls
# on an element is one that element's type has (widget_types.hpp). The unit
# tests above check cases someone thought of; this checks all of them, and a
# file that will not compile is lost whole rather than degraded.
#
# The files come straight out of the installed client's archives, as the game
# reads them. This used to want an extracted Data/interface/framexml in the
# source tree, which nobody here has, so it skipped on every run - and the
# T378 blocker (an emitted SetNonSpaceWrap on a ScrollingMessageFrame, every
# chat frame unbuilt) went out with a "passed" ctest. Skipped only when no
# client is found: WOWEE_TEST_CLIENT_DATA, else the WOWEE_TEST_CLIENT_DATA
# environment variable, else the test client's usual place.
if(NOT WOWEE_TEST_CLIENT_DATA)
    if(DEFINED ENV{WOWEE_TEST_CLIENT_DATA})
        set(_wowee_client_data "$ENV{WOWEE_TEST_CLIENT_DATA}")
    elseif(EXISTS "C:/World of Warcraft 3.3.5a.12340 deDE/Data")
        set(_wowee_client_data "C:/World of Warcraft 3.3.5a.12340 deDE/Data")
    else()
        set(_wowee_client_data "")
    endif()
    set(WOWEE_TEST_CLIENT_DATA "${_wowee_client_data}" CACHE PATH
        "An installed 3.3.5a client's Data folder, for the tests that read its archives")
endif()
add_executable(framexml_compile_check
    ${CMAKE_SOURCE_DIR}/tools/framexml_compile_check.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/xml_parser.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/framexml_emitter.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/mpq_archive_set.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(framexml_compile_check PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(framexml_compile_check SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(framexml_compile_check PRIVATE lua51 ZLIB::ZLIB)
target_compile_features(framexml_compile_check PRIVATE cxx_std_20)
add_test(NAME framexml_compiles COMMAND framexml_compile_check
         --mpq "${WOWEE_TEST_CLIENT_DATA}" "interface/framexml/")
set_tests_properties(framexml_compiles PROPERTIES SKIP_RETURN_CODE 77)

# The Blizzard addons go through the same emitter and were never checked by it.
# Their XML is where the load-on-demand panels come from - a file that will not
# compile takes its whole panel with it, and only when someone opens it.
add_test(NAME addon_xml_compiles COMMAND framexml_compile_check
         --mpq "${WOWEE_TEST_CLIENT_DATA}" "interface/addons/")
set_tests_properties(addon_xml_compiles PROPERTIES SKIP_RETURN_CODE 77)

# ── test_quest_log_rows ─────────────────────────────────────
# The quest log's display list, which every quest log index counts. Header-only.
wowee_add_test(test_quest_log_rows SOURCES test_quest_log_rows.cpp)

# ── test_nearest_target_cycle ───────────────────────────────
# Which targets the target keys go through, and in which order. Header-only.
wowee_add_test(test_nearest_target_cycle SOURCES test_nearest_target_cycle.cpp)

# Which entity a name means to the MCP tools. Header-only.
wowee_add_test(test_mcp_pick SOURCES test_mcp_pick.cpp)

# ── test_taxi_map ───────────────────────────────────────────
# The flight map's nodes, their places and the routes over them. Header-only.
wowee_add_test(test_taxi_map SOURCES test_taxi_map.cpp)

# ── test_inventory_slots ─────────────────────────────────────────
# Where the bank, its bags and the keyring sit. A wrong slot here moves an
# item somewhere real that nobody asked for, so the numbers are pinned.
add_executable(test_inventory_slots test_inventory_slots.cpp)
target_include_directories(test_inventory_slots PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_inventory_slots SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_inventory_slots PRIVATE catch2_main)
add_test(NAME inventory_slots COMMAND test_inventory_slots)
register_test_target(test_inventory_slots)

# ── test_jit_write ───────────────────────────────────────────────
# Writing to a MAP_JIT mapping, which Apple Silicon refuses until the thread
# asks. The Warden module image is mmap'd that way and then zeroed, and the
# zeroing raised SIGBUS - a crash with no bad pointer in it, found by fuzzing
# the loader with bytes a server could send.
add_executable(test_jit_write test_jit_write.cpp)
target_include_directories(test_jit_write PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_jit_write SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_jit_write PRIVATE catch2_main)
add_test(NAME jit_write COMMAND test_jit_write)
register_test_target(test_jit_write)

# ── test_warden_reloc ────────────────────────────────────────────
# Where a Warden relocation entry is allowed to point. The module comes from
# the server, so both of these decide where an attacker-supplied number may be
# written; one of them let a four-byte write land at image + 0xFFFFFFFF.
add_executable(test_warden_reloc test_warden_reloc.cpp)
target_include_directories(test_warden_reloc PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_reloc SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_reloc PRIVATE catch2_main)
add_test(NAME warden_reloc COMMAND test_warden_reloc)
register_test_target(test_warden_reloc)

# ── test_warden_formats ──────────────────────────────────────────
# The packed structs the Warden code reads packets, module images and PE
# headers through. Each replaced a set of hand-counted byte offsets, so each
# is checked against the offsets it replaced.
add_executable(test_warden_formats test_warden_formats.cpp)
target_include_directories(test_warden_formats PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_formats SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_formats PRIVATE catch2_main)
add_test(NAME warden_formats COMMAND test_warden_formats)
register_test_target(test_warden_formats)
# ── test_warden_cr_file ──────────────────────────────────────
add_executable(test_warden_cr_file test_warden_cr_file.cpp)
target_include_directories(test_warden_cr_file PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_cr_file SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_cr_file PRIVATE catch2_main OpenSSL::Crypto)
add_test(NAME warden_cr_file COMMAND test_warden_cr_file)
register_test_target(test_warden_cr_file)

# ── test_warden_crypto ───────────────────────────────────────
add_executable(test_warden_crypto
    test_warden_crypto.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/warden_crypto.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
)
target_include_directories(test_warden_crypto PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_crypto SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_crypto PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
add_test(NAME warden_crypto COMMAND test_warden_crypto)
register_test_target(test_warden_crypto)

# ── test_warden_file_build ───────────────────────────────────
add_executable(test_warden_file_build
    test_warden_file_build.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/warden_memory.cpp
)
target_include_directories(test_warden_file_build PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_file_build SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_file_build PRIVATE catch2_main OpenSSL::Crypto)
add_test(NAME warden_file_build COMMAND test_warden_file_build)
register_test_target(test_warden_file_build)

# ── test_warden_check_grader ─────────────────────────────────
# AzerothCore's own check list put to the check responder and graded by its own
# rules: a wrong answer is a ban on a live server, so it has to fail here first.
# The memory checks need the 3.3.5a client executable named in WOWEE_TEST_WOW_EXE.
# Classic fixtures use WOWEE_TEST_CLASSIC_WOW_EXE (5875); TBC fixtures use
# WOWEE_TEST_TBC_WOW_EXE (8606). Missing executables skip those cases.
add_executable(test_warden_check_grader
    test_warden_check_grader.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/warden_check_responder.cpp
    ${CMAKE_SOURCE_DIR}/src/game/warden_memory.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
)
target_include_directories(test_warden_check_grader PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_warden_check_grader SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_warden_check_grader PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
add_test(NAME warden_check_grader COMMAND test_warden_check_grader)
register_test_target(test_warden_check_grader)

# ── sweep_guard ──────────────────────────────────────────────────
# The fast interface sweeps, run as a test so they stop depending on someone
# remembering. Each fault they catch raises nothing, logs nothing and fails no
# other test: a panel drawn twice, a binding answering short, a manifest entry
# resolving to no file, bootstrap Lua replacing the binding beneath it. About
# two minutes for all of them (tools/sweep_guard.py says why it is worth
# keeping that figure true); the slower reports stay manual.
#
# In parts that ctest runs side by side: run whole, the guard was the one test
# every ctest waited for. Part 0 is the sweeps that write into the tree for a
# moment (a planted canary, a header changed and put back) and runs first, so
# no other sweep reads what they wrote; parts 1-4 are the rest, spread by
# cost. sweep_guard_parts shows the five together are every check of the
# guard, each once.
if(Python3_Interpreter_FOUND)
    set(SWEEP_GUARD_PARTS 4)
    add_test(NAME sweep_guard_parts
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/sweep_guard.py
                     --verify-parts ${SWEEP_GUARD_PARTS})
    foreach(part RANGE 0 ${SWEEP_GUARD_PARTS})
        add_test(NAME sweep_guard_${part}
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/sweep_guard.py
                         --part ${part}/${SWEEP_GUARD_PARTS})
        if(part GREATER 0)
            set_tests_properties(sweep_guard_${part} PROPERTIES DEPENDS sweep_guard_0)
        endif()
    endforeach()
endif()

# ── slash_command_names ─────────────────────────────────────────
# T369 (the user's answer): the client's own slash commands are the 3.3.5a deDE
# names plus the developer/diagnostic tools the user kept; shortcuts the client does
# not know (/rl /gkick /wts /nr /lootmethod ...) give the client's
# unknown-command line. Fails on a name in neither set. Instant.
if(Python3_Interpreter_FOUND)
    add_test(NAME slash_command_names
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tools/slash_command_names_check.py)
endif()

# ── unicorn_stub_compiles ────────────────────────────────────────
# Unicorn is optional and every build here has it, so the stub branch the
# Warden emulator falls back to compiles in no configuration anyone runs. It
# rotted that way: issue #115 was a stub defining a method the header does
# not declare, found by someone building without Unicorn and invisible to us.
# Parses the two translation units with the define removed. A second or two.
if(Python3_Interpreter_FOUND)
    add_test(NAME unicorn_stub_compiles
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tools/unicorn_stub_check.py
                     ${CMAKE_BINARY_DIR})
endif()

# ── upscale_mip_colour ──────────────────────────────────────────
# Pillow's resize weights colour by alpha, so an RGBA resize returns black
# wherever a sheet is transparent. That silently emptied every mip level below
# the base of 727 upscaled sidecars; it showed up only once an opaque M2 batch
# stopped keying its alpha away, as black holes through Silverpine's trunks at
# any distance. One line wide and invisible until someone walks a chain by
# hand. Instant.
if(Python3_Interpreter_FOUND)
    add_test(NAME upscale_mip_colour
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tools/upscale_mip_check.py)
endif()

# ── android_data_profiles ───────────────────────────────────────
# The profiles in tools/android decide what an 18 GB extraction is cut down to
# for a phone. A pattern that stops matching drops files silently and only says
# so on a device. It has happened once already: * crossed a separator and a
# trailing /** was compared literally, so one exclusion matched nothing at all.
# Needs no extraction, so it runs here rather than by hand. Instant.
if(Python3_Interpreter_FOUND)
    add_test(NAME android_data_profiles
             COMMAND ${Python3_EXECUTABLE}
                     ${CMAKE_SOURCE_DIR}/tools/android/test_data_profiles.py)
endif()

# ── test_chat_types ─────────────────────────────────────────────
# A chat type is a byte off the wire and the event name is built from it, so a
# value missing from the enum is a line of chat that never appears - no error,
# no log. The whole run between LOOT and the battleground block was absent once.
wowee_add_test(test_chat_types
    SOURCES test_chat_types.cpp)

# ── test_chat_channels ──────────────────────────────────────────
# The zone channels are joined by ChatChannels.dbc id under the client's own
# localized names, numbered by slot, and their notices are words for the
# interface's strings. Joined by English name they were private channels
# called "General" on a German client (game/chat_channels.hpp).
wowee_add_test(test_chat_channels
    SOURCES test_chat_channels.cpp)

# ── test_interface_text ─────────────────────────────────────────
# Loot, money and roll lines in the interface's own GlobalStrings, picked from
# the packet the way the client picks them - not "Looted: 5c" in English on
# a German client (game/interface_text.hpp).
wowee_add_test(test_interface_text
    SOURCES test_interface_text.cpp)

# ── test_chat_window_background ─────────────────────────────────
# The chat panel is a white image the interface tints, so the colour this client
# saves is the whole of what it looks like - and it saved white at full alpha,
# which covers the chat with the text lost in it. Fixing the default left every
# install that had already written that white unfixed, and it came back as a
# report after the fix had shipped.
wowee_add_test(test_chat_window_background
    SOURCES test_chat_window_background.cpp)

# ── test_text_tokens ────────────────────────────────────────
# The server writes the player as a blank - "$N, you have done well" - and the
# client fills it in. Nothing did on the chat path, so every scripted NPC in the
# game addressed the player as "$N". Pure: the substitution takes the four facts
# it needs about the reader rather than a client.
add_executable(test_text_tokens test_text_tokens.cpp ${CMAKE_SOURCE_DIR}/src/game/text_tokens.cpp)
target_include_directories(test_text_tokens PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_text_tokens SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_text_tokens PRIVATE catch2_main)
add_test(NAME text_tokens COMMAND test_text_tokens)
register_test_target(test_text_tokens)

# ── test_reputation_standing ────────────────────────────────
# Header-only and constexpr, so this needs nothing linked: the point is that the
# thresholds have one home now and stay put.
add_executable(test_reputation_standing test_reputation_standing.cpp)
target_include_directories(test_reputation_standing PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_reputation_standing SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_reputation_standing PRIVATE catch2_main)
add_test(NAME reputation_standing COMMAND test_reputation_standing)
register_test_target(test_reputation_standing)

# ── test_widget_tree ────────────────────────────────────────
add_executable(test_widget_tree
    test_widget_tree.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/widget_tree.cpp
)
target_include_directories(test_widget_tree PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_widget_tree SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_widget_tree PRIVATE catch2_main)
add_test(NAME widget_tree COMMAND test_widget_tree)
register_test_target(test_widget_tree)

# ── test_tooltip_line_strings ───────────────────────────────
# A tooltip's lines held by its TextLeft<n> / TextRight<n> font strings.
wowee_add_test(test_tooltip_line_strings SOURCES
    test_tooltip_line_strings.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/tooltip_line_strings.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/widget_tree.cpp
)

# ── test_memory_growth ──────────────────────────────────────
# Which owners of memory keep growing from one map change to the next.
wowee_add_test(test_memory_growth SOURCES
    test_memory_growth.cpp
)

# ── test_achievement_lists ──────────────────────────────────
# What the achievement and statistics windows list, and their numbers' text.
wowee_add_test(test_achievement_lists SOURCES
    test_achievement_lists.cpp
)

# ── test_row_selection ──────────────────────────────────────
# What a list's selection is of, rather than where it was.
wowee_add_test(test_row_selection SOURCES
    test_row_selection.cpp
)

# ── test_text_edit ──────────────────────────────────────────
wowee_add_test(test_text_edit SOURCES
    test_text_edit.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/text_edit.cpp
)

# ── test_escape_action ──────────────────────────────────────
add_executable(test_escape_action
    test_escape_action.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/escape_action.cpp
)
target_include_directories(test_escape_action PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_escape_action SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_escape_action PRIVATE catch2_main)
add_test(NAME escape_action COMMAND test_escape_action)
register_test_target(test_escape_action)

# ── test_placement_rotation ─────────────────────────────────
wowee_add_test(test_placement_rotation
    SOURCES test_placement_rotation.cpp)

# ── test_water_mask ─────────────────────────────────────────
add_executable(test_water_mask
    test_water_mask.cpp
)
target_include_directories(test_water_mask PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_water_mask SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_water_mask PRIVATE catch2_main)
add_test(NAME water_mask COMMAND test_water_mask)
register_test_target(test_water_mask)

# ── test_addon_globals ──────────────────────────────────────
add_executable(test_addon_globals
    test_addon_globals.cpp
)
target_include_directories(test_addon_globals PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_addon_globals SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_addon_globals PRIVATE catch2_main)
add_test(NAME addon_globals COMMAND test_addon_globals)
register_test_target(test_addon_globals)

# ── test_client_saved_variables ─────────────────────────────
add_executable(test_client_saved_variables
    test_client_saved_variables.cpp
)
target_include_directories(test_client_saved_variables PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_client_saved_variables SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_client_saved_variables PRIVATE catch2_main)
add_test(NAME client_saved_variables COMMAND test_client_saved_variables)
register_test_target(test_client_saved_variables)

# ── test_movie_rules ────────────────────────────────────────
add_executable(test_movie_rules
    test_movie_rules.cpp
)
target_include_directories(test_movie_rules PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_movie_rules SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_movie_rules PRIVATE catch2_main)
add_test(NAME movie_rules COMMAND test_movie_rules)
register_test_target(test_movie_rules)

# ── test_loose_movies ───────────────────────────────────────
add_executable(test_loose_movies
    test_loose_movies.cpp
    ${CMAKE_SOURCE_DIR}/tools/asset_extract/loose_movies.cpp
    ${CMAKE_SOURCE_DIR}/tools/asset_extract/path_mapper.cpp
    ${CMAKE_SOURCE_DIR}/tools/asset_extract/manifest_writer.cpp
)
target_include_directories(test_loose_movies PRIVATE ${TEST_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/tools/asset_extract)
target_include_directories(test_loose_movies SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_loose_movies PRIVATE catch2_main ZLIB::ZLIB)
add_test(NAME loose_movies COMMAND test_loose_movies)
register_test_target(test_loose_movies)

# ── test_monster_move_facing ─────────────────────────────────
# SMSG_MONSTER_MOVE's move-type byte and the facing after it, which three
# expansion parsers used to read for themselves. A wrong length here misreads
# every field that follows.
wowee_add_test(test_monster_move_facing
    SOURCES test_monster_move_facing.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
            ${CMAKE_SOURCE_DIR}/src/game/spline_packet.cpp)

# ── test_wire_format ─────────────────────────────────────────
# World packet header layouts (network/wire_format.hpp). Header-only.
wowee_add_test(test_wire_format
    SOURCES test_wire_format.cpp)

# ── test_packet ──────────────────────────────────────────────
add_executable(test_packet
    test_packet.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_packet PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_packet SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_packet PRIVATE catch2_main)
add_test(NAME packet COMMAND test_packet)
register_test_target(test_packet)

# ── test_bit_packet ──────────────────────────────────────────
add_executable(test_bit_packet
    test_bit_packet.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_bit_packet PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_bit_packet SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_bit_packet PRIVATE catch2_main)
add_test(NAME bit_packet COMMAND test_bit_packet)
register_test_target(test_bit_packet)

# ── test_srp ─────────────────────────────────────────────────
add_executable(test_srp
    test_srp.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/auth/srp.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/big_num.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
)
target_include_directories(test_srp PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_srp SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_srp PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
add_test(NAME srp COMMAND test_srp)
register_test_target(test_srp)

# ── test_m2_ribbon_tracks ────────────────────────────────────
# A ribbon emitter's alpha and visibility tracks, whose keys are fixed16 and
# bytes rather than floats. Real-asset coverage; skips when unextracted.
add_executable(test_m2_ribbon_tracks
    test_m2_ribbon_tracks.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
)
target_include_directories(test_m2_ribbon_tracks PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_ribbon_tracks SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_ribbon_tracks PRIVATE catch2_main)
wowee_test_link_glm(test_m2_ribbon_tracks)
add_test(NAME m2_ribbon_tracks COMMAND test_m2_ribbon_tracks)
register_test_target(test_m2_ribbon_tracks)

# ── test_shapeshift_forms ────────────────────────────────────
# The stance bar's three questions, which used to be three different lists.
wowee_add_test(test_shapeshift_forms
    SOURCES test_shapeshift_forms.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/shapeshift_forms.cpp)

# ── test_difficulty_change ───────────────────────────────────
# SMSG_CHANGEPLAYER_DIFFICULTY_RESULT's errors and the cooldown's wording.
wowee_add_test(test_difficulty_change
    SOURCES test_difficulty_change.cpp
            ${TEST_COMMON_SOURCES})

# ── test_server_notices ──────────────────────────────────────
# The game errors MSG_QUEST_PUSH_RESULT, the voice and GM ticket notices and
# SMSG_READ_ITEM_FAILED come down to, row by row of the client's table.
wowee_add_test(test_server_notices
    SOURCES test_server_notices.cpp
            ${TEST_COMMON_SOURCES})

# ── test_world_leave_sound ───────────────────────────────────
# The teleports that unload the world's sound.
wowee_add_test(test_world_leave_sound
    SOURCES test_world_leave_sound.cpp
            ${TEST_COMMON_SOURCES})

# ── test_world_sound_hold ────────────────────────────────────
# The world's sound held behind a loading screen.
wowee_add_test(test_world_sound_hold
    SOURCES test_world_sound_hold.cpp
            ${TEST_COMMON_SOURCES})

# ── test_sound_distance ──────────────────────────────────────
# A 3D sound heard out to its DistanceCutoff and no further.
wowee_add_test(test_sound_distance
    SOURCES test_sound_distance.cpp
            ${TEST_COMMON_SOURCES})

# ── test_play_limit ──────────────────────────────────────────
# How many sounds of a counted kind play at once: footfalls, error speech.
wowee_add_test(test_play_limit
    SOURCES test_play_limit.cpp
            ${TEST_COMMON_SOURCES})

# ── test_voice_priority ──────────────────────────────────────
# Which sounds keep a voice past Sound_NumChannels: priority, then loudness.
wowee_add_test(test_voice_priority
    SOURCES test_voice_priority.cpp)

# ── test_vocal_error ─────────────────────────────────────────
# Which game errors the character speaks, and the line each one is.
wowee_add_test(test_vocal_error
    SOURCES test_vocal_error.cpp
            ${TEST_COMMON_SOURCES})

# ── test_cast_failure_error ──────────────────────────────────
# The game error a refused cast goes through, and the line it speaks.
wowee_add_test(test_cast_failure_error
    SOURCES test_cast_failure_error.cpp
            ${TEST_COMMON_SOURCES})

# ── test_loot_error ──────────────────────────────────────────
# A refused loot's game error, and the line it speaks.
wowee_add_test(test_loot_error
    SOURCES test_loot_error.cpp
            ${TEST_COMMON_SOURCES})

# ── test_sound_filter ────────────────────────────────────────
# A SoundFilter chain's units over a clip: echo, pitch, low pass, bypass.
wowee_add_test(test_sound_filter
    SOURCES test_sound_filter.cpp
            ${CMAKE_SOURCE_DIR}/src/audio/sound_filter.cpp
            ${TEST_COMMON_SOURCES})

# ── test_tile_size_agreement ─────────────────────────────────
# The ADT tile size, which three headers each declared and two files spelled
# with two fewer decimals. Pins the value against its own arithmetic.
wowee_add_test(test_tile_size_agreement
    SOURCES test_tile_size_agreement.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/terrain_mesh.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_chunk_surface ───────────────────────────────────────
# Where a point inside a terrain chunk sits in the world. The clutter and
# doodad scatterers each had their own copy, including the crossed axes.
wowee_add_test(test_chunk_surface
    SOURCES test_chunk_surface.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/terrain_mesh.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_detail_doodad_shade ─────────────────────────────────
# Ground cover's colour, baked shadow and normal (pipeline/detail_doodad_shade.hpp).
wowee_add_test(test_detail_doodad_shade
    SOURCES test_detail_doodad_shade.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_wmo_sidn ────────────────────────────────────────────
# A WMO material's window light and the emissive the MapObj programs add.
wowee_add_test(test_wmo_sidn
    SOURCES test_wmo_sidn.cpp
            ${TEST_COMMON_SOURCES})

# ── test_cube_texture ────────────────────────────────────────
# Which BLPs the client loads as cube maps, and its face order.
wowee_add_test(test_cube_texture
    SOURCES test_cube_texture.cpp
            ${TEST_COMMON_SOURCES})

# ── test_spline_body ─────────────────────────────────────────
# The body of SMSG_MONSTER_MOVE, whose head two parsers shared and neither
# covered. Checked against AzerothCore's own WriteCommonMonsterMovePart.
wowee_add_test(test_spline_body
    SOURCES test_spline_body.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/spline_packet.cpp
            ${CMAKE_SOURCE_DIR}/src/network/packet.cpp)

# ── test_spline ──────────────────────────────────────────────
wowee_add_test(test_spline
    SOURCES test_spline.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp
            ${CMAKE_SOURCE_DIR}/src/game/spline_packet.cpp
            ${CMAKE_SOURCE_DIR}/src/network/packet.cpp)

# ── test_transport_path_repo ─────────────────────────────────
wowee_add_test(test_transport_path_repo
    SOURCES test_transport_path_repo.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/transport_path_repository.cpp
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/mpq_archive_set.cpp)
# AssetManager's destructor (used here) owns the MPQ archive set.
target_link_libraries(test_transport_path_repo PRIVATE ZLIB::ZLIB)

# ── test_opcode_table ────────────────────────────────────────
add_executable(test_opcode_table
    test_opcode_table.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/opcode_table.cpp
)
target_include_directories(test_opcode_table PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_opcode_table SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_opcode_table PRIVATE catch2_main)
add_test(NAME opcode_table COMMAND test_opcode_table)
register_test_target(test_opcode_table)

# ── test_equipment_set_packets ───────────────────────────────
# Every guid in the equipment-set family is packed and all twenty were read and
# written as fixed eight-byte values - plus an ignore mask that the server does
# not send at all. Saving a set could never have worked.
add_executable(test_equipment_set_packets
    test_equipment_set_packets.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_equipment_set_packets PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_equipment_set_packets SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_equipment_set_packets PRIVATE catch2_main)
add_test(NAME equipment_set_packets COMMAND test_equipment_set_packets)
register_test_target(test_equipment_set_packets)

# ── test_auction_sort_packet ─────────────────────────────────
# The sort block on CMSG_AUCTION_LIST_ITEMS was a hardcoded zero, and the
# browse tab re-queries rather than sorting locally, so its column headers did
# nothing at all. Two orderings have to agree and they run opposite ways.
wowee_add_test(test_auction_sort_packet
    SOURCES test_auction_sort_packet.cpp
            ${CMAKE_SOURCE_DIR}/src/network/packet.cpp)

# ── test_achievement_criteria ────────────────────────────────
# The criteria progress record. Its counter is a packed guid and was read as a
# fixed uint64, which put every field behind it out of place - and in the login
# message, where records repeat until a sentinel, took the whole list with it.
add_executable(test_achievement_criteria
    test_achievement_criteria.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_achievement_criteria PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_achievement_criteria SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_achievement_criteria PRIVATE catch2_main)
add_test(NAME achievement_criteria COMMAND test_achievement_criteria)
register_test_target(test_achievement_criteria)

# ── test_taxi_packets ────────────────────────────────────────
# The multi-hop flight request. A field the server does not read was being
# written between the guid and the node count, so the count was read as a node
# and every route longer than one hop was refused.
wowee_add_packet_test(test_taxi_packets)

# ── test_use_item_packet ─────────────────────────────────────
wowee_add_packet_test(test_use_item_packet)
wowee_add_packet_test(test_auth_session_addons)

# ── test_normal_map ────────────────────────────────────────────────────
# The normal-map pass the character and WMO renderers used to duplicate. Both
# copies lived inside a renderer class and needed a Vulkan context to reach, so
# this is its first test.
wowee_add_test(test_normal_map
    SOURCES test_normal_map.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/rendering/normal_map.cpp)

# ── test_slow_allocation ─────────────────────────────────────
# The log line of an image or buffer allocation that held its thread a second.
wowee_add_test(test_slow_allocation
    SOURCES test_slow_allocation.cpp
            ${TEST_COMMON_SOURCES})

# ── test_spatial_grid ────────────────────────────────────────
# The uniform grid the M2 and WMO renderers narrow collision queries with. Both
# had their own copy, private to a renderer and unreachable without a Vulkan
# context, so this is its first test.
wowee_add_test(test_spatial_grid
    SOURCES test_spatial_grid.cpp
            ${TEST_COMMON_SOURCES})

# ── test_cata_movement ─────────────────────────────────────────────────
# The 109 Cataclysm movement layouts derived from a 4.3.4 core, and the reader
# that executes them. Runs from the source dir for the derived JSON.
add_executable(test_cata_movement
    test_cata_movement.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/cata_movement.cpp
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp)
target_include_directories(test_cata_movement PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_cata_movement SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_cata_movement PRIVATE catch2_main)
wowee_test_link_glm(test_cata_movement)
add_test(NAME cata_movement COMMAND test_cata_movement
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
register_test_target(test_cata_movement)

# ── test_base_fallback ─────────────────────────────────────────────────
# Whether one client's asset tree may answer for another's missing files.
add_executable(test_base_fallback
    test_base_fallback.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_base_fallback PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_base_fallback SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_base_fallback PRIVATE catch2_main)
add_test(NAME base_fallback COMMAND test_base_fallback)
register_test_target(test_base_fallback)

# ── test_override_add ──────────────────────────────────────────────────
# A pack may add files, not only replace them. An addition has no manifest
# entry to resolve against, and resolution used to stop there.
add_executable(test_override_add
    test_override_add.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp)
target_include_directories(test_override_add PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_override_add SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_override_add PRIVATE catch2_main)
wowee_test_link_glm(test_override_add)
add_test(NAME override_add COMMAND test_override_add)
register_test_target(test_override_add)

# ── test_asset_manifest_load ───────────────────────────────────────────
# The 32 MB asset manifest, pinned so a change to how it is read cannot change
# what it read. Skips when Data/manifest.json is not in the checkout.
add_executable(test_asset_manifest_load
    test_asset_manifest_load.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/asset_manifest.cpp)
target_include_directories(test_asset_manifest_load PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_asset_manifest_load SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_asset_manifest_load PRIVATE catch2_main)
wowee_test_link_glm(test_asset_manifest_load)
add_test(NAME asset_manifest_load COMMAND test_asset_manifest_load
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
register_test_target(test_asset_manifest_load)

# ── test_macro_text ──────────────────────────────────────────
# Reading a macro body. The action bar and the chat panel each had their own
# copy of the line walk, neither with a test.
wowee_add_test(test_macro_text
    SOURCES test_macro_text.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/ui/macro_text.cpp)

# ── test_water_surface_grid ──────────────────────────────────
# Projecting a world position onto a water surface's grid, which
# water_renderer.cpp did in four places and never tested.
wowee_add_test(test_water_surface_grid
    SOURCES test_water_surface_grid.cpp
            ${TEST_COMMON_SOURCES})

# ── test_client_liquid ───────────────────────────────────────
# How the client draws a liquid: its frame stepping, depth tables, ramps and
# texture coordinates (rendering/client_liquid.hpp).
wowee_add_test(test_client_liquid
    SOURCES test_client_liquid.cpp
            ${TEST_COMMON_SOURCES})

# ── test_client_proc_water ───────────────────────────────────
# Procedural water's wave manager and constants (rendering/client_proc_water.hpp).
wowee_add_test(test_client_proc_water
    SOURCES test_client_proc_water.cpp
            ${TEST_COMMON_SOURCES})

# ── test_dxt_block ───────────────────────────────────────────
# The colour half of a DXT block, decoded three times in blp_loader.cpp and
# never tested; the BLP tests stop at header validation.
wowee_add_test(test_dxt_block
    SOURCES test_dxt_block.cpp
            ${TEST_COMMON_SOURCES})

# ── test_vertex_layouts ──────────────────────────────────────
# The WMO and terrain vertex layouts against the shaders that read them. Each
# layout was stated three or four times, once with the stride and every offset
# as a literal; the shader source is the outside oracle.
add_executable(test_vertex_layouts
    test_vertex_layouts.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_vertex_layouts PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_vertex_layouts SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_vertex_layouts PRIVATE catch2_main)
wowee_test_link_glm(test_vertex_layouts)
add_test(NAME vertex_layouts COMMAND test_vertex_layouts)
register_test_target(test_vertex_layouts)

# ── test_movement_flags ──────────────────────────────────────
# What the movement flag word means. Two handlers spelled these out against
# their own copy of the flags; they now both ask MovementInfo. Header-only, so
# no sources beyond the common set.
wowee_add_test(test_movement_flags
    SOURCES test_movement_flags.cpp
            ${TEST_COMMON_SOURCES})

# ── test_teleport_ack_gate ───────────────────────────────────
# When MSG_MOVE_TELEPORT_ACK goes out: after the area about the new place is in.
# Header-only.
wowee_add_test(test_teleport_ack_gate
    SOURCES test_teleport_ack_gate.cpp
            ${TEST_COMMON_SOURCES})

# ── test_transport_entry_wait ────────────────────────────────
# A transfer on a transport ends its load once the transport is known on the
# new map, not with the rider at the map's origin. Header-only.
wowee_add_test(test_transport_entry_wait
    SOURCES test_transport_entry_wait.cpp
            ${TEST_COMMON_SOURCES})

# ── test_attacker_state_layout ─────────────────────────────────────────
# SMSG_ATTACKERSTATEUPDATE for classic and TBC, pinned before the shared head
# was factored out. Same link set as the other two layout tests.
wowee_add_packet_test(test_attacker_state_layout)

# ── test_combat_log_layout ─────────────────────────────────────────────
# The 3.3.5 combat log packets as TrinityCore and AzerothCore send them, against
# the client's readers: SMSG_ATTACKERSTATEUPDATE and the spell logs with full guids
# or effect tables.
wowee_add_packet_test(test_combat_log_layout)

# ── test_aura_cast_packet_layout ───────────────────────────────────────
# SMSG_AURA_UPDATE(_ALL) as the client reads them, and the ids after
# SMSG_CAST_FAILED's result.
wowee_add_packet_test(test_aura_cast_packet_layout)

# ── test_item_packet_layout ────────────────────────────────────────────
# SMSG_ITEM_QUERY_SINGLE_RESPONSE as the client reads the record: no BuyCount.
wowee_add_packet_test(test_item_packet_layout)

# ── test_social_packet_layout ──────────────────────────────────────────
# SMSG_MESSAGECHAT's battleground and foreign-whisper bodies and
# SMSG_RAID_INSTANCE_INFO's saves.
wowee_add_packet_test(test_social_packet_layout)

# ── test_vendor_packet_layout ──────────────────────────────────────────
# SMSG_LIST_INVENTORY's fixed 32-byte items and empty-list reason.
wowee_add_packet_test(test_vendor_packet_layout)

# ── test_spell_damage_log_layout ───────────────────────────────────────
# SMSG_SPELLNONMELEEDAMAGELOG before WotLK, pinned before the Classic and TBC
# readers were merged. The expansions differ by one field - overkill - and
# reading it where it is absent shifts everything after it by four bytes.
wowee_add_packet_test(test_spell_damage_log_layout)

# ── test_prewotlk_build_packets ────────────────────────────────────────
# The three client packets Classic and TBC build identically, pinned before
# the builders were merged. Each is a WotLK packet minus a leading packed GUID
# or a trailing uint32, and sending the extra bytes fails silently.
wowee_add_packet_test(test_prewotlk_build_packets)

# ── test_item_query_layout ─────────────────────────────────────────────
# SMSG_ITEM_QUERY_SINGLE_RESPONSE for classic and TBC, pinned before the two
# readers were merged. Same link set as test_char_enum_layout.
wowee_add_packet_test(test_item_query_layout)

# ── test_wdb_cache ─────────────────────────────────────────────────────
# itemcache.wdb kept between runs (T566): the client's header and records, stale and
# cut-short files, the realm's version.
wowee_add_packet_test(test_wdb_cache SOURCES ${CMAKE_SOURCE_DIR}/src/game/wdb_cache.cpp)

# ── test_guild_bank_list ───────────────────────────────────────────────
# SMSG_GUILD_BANK_LIST, whose tab-name block comes only with a full update of
# tab zero.
wowee_add_packet_test(test_guild_bank_list)

# ── test_guild_event_money ─────────────────────────────────────────────
# SMSG_GUILD_EVENT past type 13: the guild bank's events, and the balance they
# carry as sixteen hex digits. They used to reach guild chat verbatim.
wowee_add_packet_test(test_guild_event_money)

# ── test_gameobject_query_layout ───────────────────────────────────────
# SMSG_GAMEOBJECT_QUERY_RESPONSE, parsed three times, differing only in how
# many strings sit before the twenty-four data fields.
wowee_add_packet_test(test_gameobject_query_layout)

# ── test_guild_roster_layout ───────────────────────────────────────────
# SMSG_GUILD_ROSTER, parsed by three separate functions with no coverage at
# all. Same link set as test_char_enum_layout, and for the same reason.
wowee_add_packet_test(test_guild_roster_layout)

# ── test_char_enum_layout ──────────────────────────────────────────────
# SMSG_CHAR_ENUM, parsed by three separate functions with no coverage at all.
# Links the same set test_taxi_packets does: the classic and TBC parsers pull
# in the rest of the packet layer through their shared base.
wowee_add_packet_test(test_char_enum_layout)

# ── test_loot_response_packet ─────────────────────────────────────────
# The quest-item section is WotLK's, and whether the parser looks for it comes
# from this client's configured expansion rather than from the realm. A
# mismatch used to lose the whole response - regular items included - so a
# chest opened and no window came up.
wowee_add_packet_test(test_loot_response_packet)

# ── test_battlefield_status_packet ─────────────────────────────────────
# SMSG_BATTLEFIELD_STATUS, whose header was read two bytes short.
wowee_add_packet_test(test_battlefield_status_packet)

# ── test_lfg_join_packet ─────────────────────────────────────
# Every field of CMSG_LFG_JOIN, which was wrong in every field and silent.
wowee_add_packet_test(test_lfg_join_packet)

# ── test_learn_talent_packet ─────────────────────────────────
# The rank field counts from zero on the wire and from one everywhere else.
wowee_add_packet_test(test_learn_talent_packet)

# ── test_cancel_cast_packet ─────────────────────────────────
# CMSG_CANCEL_CAST: a one-byte cast count, then the spell id.
wowee_add_packet_test(test_cancel_cast_packet)

# ── test_item_query_sockets ─────────────────────────────────
# The socket block of the item query, which the layout sweep cannot reach.
wowee_add_packet_test(test_item_query_sockets)

# ── test_item_stat_names ────────────────────────────────────
# Which of the two stat-name tables answers for the five primaries. A random
# suffix rolls raw ITEM_MOD types and was reading the table that names only the
# extras, so every animal suffix listed no stats at all.
wowee_add_test(test_item_stat_names SOURCES test_item_stat_names.cpp)

# ── test_mail_packets ───────────────────────────────────────
wowee_add_packet_test(test_mail_packets)

# ── test_mail_text ──────────────────────────────────────────
# What a letter in the mailbox shows, and which attachment a call names.
wowee_add_packet_test(test_mail_text)

# ── test_raid_target_packets ────────────────────────────────
wowee_add_packet_test(test_raid_target_packets)

# ── test_entity ──────────────────────────────────────────────
wowee_add_test(test_entity
    SOURCES test_entity.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/entity.cpp
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp)

# ── test_dbc_loader ──────────────────────────────────────────
add_executable(test_dbc_loader
    test_dbc_loader.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
)
target_include_directories(test_dbc_loader PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_dbc_loader SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_dbc_loader PRIVATE catch2_main)
# poi_row.hpp (T414) reaches glm.
wowee_test_link_glm(test_dbc_loader)
add_test(NAME dbc_loader COMMAND test_dbc_loader)
register_test_target(test_dbc_loader)

# ── test_m2_structs ──────────────────────────────────────────
wowee_add_test(test_m2_structs
    SOURCES test_m2_structs.cpp
            ../src/rendering/m2_model_classifier.cpp)

# ── test_m2_color_alpha ──────────────────────────────────────
# Loads the peasant lumberjack carry models (WotLK v264 + vanilla v256) and
# pins the M2 color-alpha track parsing that hides the duplicate wood bundle.
add_executable(test_m2_color_alpha
    test_m2_color_alpha.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_m2_color_alpha PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_color_alpha SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_color_alpha PRIVATE catch2_main)
wowee_test_link_glm(test_m2_color_alpha)
add_test(NAME m2_color_alpha COMMAND test_m2_color_alpha)
register_test_target(test_m2_color_alpha)

# ── test_m2_footstep_events ──────────────────────────────────
# Loads real WotLK v264 + vanilla v256 models and pins the $FSD footfall
# event parsing that syncs footstep audio to foot-strike keyframes.
add_executable(test_m2_footstep_events
    test_m2_footstep_events.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_m2_footstep_events PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_footstep_events SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_footstep_events PRIVATE catch2_main)
wowee_test_link_glm(test_m2_footstep_events)
add_test(NAME m2_footstep_events COMMAND test_m2_footstep_events)
register_test_target(test_m2_footstep_events)

# ── test_blp_loader ──────────────────────────────────────────
add_executable(test_blp_loader
    test_blp_loader.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
)
target_include_directories(test_blp_loader PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_blp_loader SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_blp_loader PRIVATE catch2_main)
add_test(NAME blp_loader COMMAND test_blp_loader)
register_test_target(test_blp_loader)

# ── test_dds_sidecar ─────────────────────────────────────────
# The block-compressed override the upscale pass writes. A DDS header read
# wrongly is not an error - it is a texture at the wrong size, or a mip chain
# that runs off the end of the file.
add_executable(test_dds_sidecar
    test_dds_sidecar.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
)
target_include_directories(test_dds_sidecar PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_dds_sidecar SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_dds_sidecar PRIVATE catch2_main)
add_test(NAME dds_sidecar COMMAND test_dds_sidecar)
register_test_target(test_dds_sidecar)

# ── test_blp_alpha_scan ──────────────────────────────────────
# M2 textures were decoded to RGBA8 so something could walk every fourth byte
# and learn whether the texture had any transparency. The block scan that
# replaced it has to answer the same, on real files rather than on the cases
# someone thought to write down.
add_executable(test_blp_alpha_scan
    test_blp_alpha_scan.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
)
target_include_directories(test_blp_alpha_scan PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_blp_alpha_scan SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_blp_alpha_scan PRIVATE catch2_main)
add_test(NAME blp_alpha_scan COMMAND test_blp_alpha_scan)
register_test_target(test_blp_alpha_scan)

# ── test_blp_alpha_silhouette ────────────────────────────────
# A batch marked opaque does not read its texture's alpha, and M2 atlases carry
# alpha belonging to other layers. Keying on it put a hole in the middle of
# every Silverpine trunk, so the scan that tells a real silhouette from a
# leftover has to hold on both populations.
add_executable(test_blp_alpha_silhouette
    test_blp_alpha_silhouette.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
)
target_include_directories(test_blp_alpha_silhouette PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_blp_alpha_silhouette SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_blp_alpha_silhouette PRIVATE catch2_main)
add_test(NAME blp_alpha_silhouette COMMAND test_blp_alpha_silhouette)
register_test_target(test_blp_alpha_silhouette)

# ── test_frustum ─────────────────────────────────────────────
wowee_add_test(test_frustum
    SOURCES test_frustum.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/frustum.cpp)

# ── test_rt_bvh ──────────────────────────────────────────────
# The hierarchy the software ray tracer walks, against a brute-force scan.
wowee_add_test(test_rt_bvh
    SOURCES test_rt_bvh.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/rt_bvh.cpp)

# ── test_rt_gi_volume ────────────────────────────────────────
# Header-only: where the irradiance probes are stored, scrolled and listed,
# and the octahedral tiles' borders, against what the shaders assume.
wowee_add_test(test_rt_gi_volume
    SOURCES test_rt_gi_volume.cpp)

# ── test_rt_reconstruct ──────────────────────────────────────
# Header-only: positions unprojected relative to the camera, so a close
# surface's normal survives the world's large coordinates.
wowee_add_test(test_rt_reconstruct
    SOURCES test_rt_reconstruct.cpp)

# ── test_rt_gbuffer ──────────────────────────────────────────
# Header-only: the G-buffer the opaque surfaces write beside their colour, and
# the apply pass over it, against the forward shaders' own lighting formulas.
wowee_add_test(test_rt_gbuffer
    SOURCES test_rt_gbuffer.cpp)

# ── test_rt_see_through ──────────────────────────────────────
# Header-only: the traced lights of a unit drawn see-through, by the shader's
# own source.
wowee_add_test(test_rt_see_through
    SOURCES test_rt_see_through.cpp)

# ── test_rt_upsample ─────────────────────────────────────────
# Header-only: how a pixel finds its own surface among the half-resolution
# traced texels at an edge, and how a texel keeps its history there.
wowee_add_test(test_rt_upsample
    SOURCES test_rt_upsample.cpp)

# ── test_rt_light_storey ─────────────────────────────────────
# Header-only: the storey a building's light shades - from the floor below it
# to the face above it - and which baked colours it leaves as painted.
wowee_add_test(test_rt_light_storey
    SOURCES test_rt_light_storey.cpp)

# ── test_thread_pool_parallel_for ───────────────────────────
# Every item once, back only when all are done, also with the pool busy.
wowee_add_test(test_thread_pool_parallel_for
    SOURCES test_thread_pool_parallel_for.cpp)
target_link_libraries(test_thread_pool_parallel_for PRIVATE Threads::Threads)

# ── test_watched_units ──────────────────────────────────────
# The units the channel, fishing-line and loot sparkle passes look at.
wowee_add_test(test_watched_units
    SOURCES test_watched_units.cpp)

# ── test_rt_point_lights ─────────────────────────────────────
# An M2's lights read from a synthetic file and placed by their bone, a
# building's, the falloff the trace shader shares, and which lights a crowded
# view keeps.
wowee_add_test(test_rt_point_lights
    SOURCES test_rt_point_lights.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_rt_fire_color ──────────────────────────────────────
wowee_add_test(test_rt_fire_color
    SOURCES test_rt_fire_color.cpp)

# ── test_rt_glow_pulse ───────────────────────────────────────
# A glow card's bone pulse for its traced light.
wowee_add_test(test_rt_glow_pulse
    SOURCES test_rt_glow_pulse.cpp
            ${TEST_COMMON_SOURCES})

# ── test_m2_vertex_lights ────────────────────────────────────
# The client's M2 point lights outside the ray traced lighting.
wowee_add_test(test_m2_vertex_lights
    SOURCES test_m2_vertex_lights.cpp
            ${TEST_COMMON_SOURCES})

# ── test_rt_particle_lights ──────────────────────────────────
# An emitter's particle light split along its particles' mean path.
wowee_add_test(test_rt_particle_lights
    SOURCES test_rt_particle_lights.cpp
            ${TEST_COMMON_SOURCES})

# ── test_rt_light_kinds ──────────────────────────────────────
# The Debug Graphics view of the lights' kinds: a name and a colour of its
# own for each, the trace shader's list the same, the kind in the GPU record.
wowee_add_test(test_rt_light_kinds
    SOURCES test_rt_light_kinds.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_rt_glow ─────────────────────────────────────────────
# Header-only: what glows gathered into patches at load, their lights, an
# emitter's particles summed into one, and the lamps' light by day.
wowee_add_test(test_rt_glow
    SOURCES test_rt_glow.cpp)

# ── test_shadow_sun ──────────────────────────────────────────
# The shadows' sun near the horizon: handed over, not switched.
wowee_add_test(test_shadow_sun
    SOURCES test_shadow_sun.cpp)

# ── test_shadow_unit_tile ────────────────────────────────────
# The units' own tile of the shadow atlas: when, where, which units, and the
# shaders that read it.
wowee_add_test(test_shadow_unit_tile
    SOURCES test_shadow_unit_tile.cpp)

# -- test_sound_entry: a SoundEntries row's file path and the swings its flags ask.
wowee_add_test(test_sound_entry
    SOURCES test_sound_entry.cpp)

# -- test_click_to_move: the reach per kind, the turn and the frame step of click-to-move.
wowee_add_test(test_click_to_move
    SOURCES test_click_to_move.cpp)

# -- test_camera_smooth: the camera swinging back behind as the character moves.
wowee_add_test(test_camera_smooth
    SOURCES test_camera_smooth.cpp)

# -- test_is_falling: what IsFalling() tests.
wowee_add_test(test_is_falling
    SOURCES test_is_falling.cpp)

# -- test_swim_pitch: the tilt of a swimming or flying player's body.
wowee_add_test(test_swim_pitch
    SOURCES test_swim_pitch.cpp)

# -- test_rt_lamp_wrap: the lamps' wrapped N.L and the "Softer lamp light" switch.
wowee_add_test(test_rt_lamp_wrap
    SOURCES test_rt_lamp_wrap.cpp)

# -- test_rt_memory_guard: whether there is memory for the ray tracing.
wowee_add_test(test_rt_memory_guard
    SOURCES test_rt_memory_guard.cpp)

# -- test_parallel_build: the pipeline variants built on a few threads.
wowee_add_test(test_parallel_build
    SOURCES test_parallel_build.cpp ${CMAKE_SOURCE_DIR}/src/rendering/parallel_build.cpp)

# -- test_msaa_memory: whether the multisampled scene fits before a raise (U10).
wowee_add_test(test_msaa_memory
    SOURCES test_msaa_memory.cpp)

# -- test_rt_water: the ray traced water's optics.
wowee_add_test(test_rt_water
    SOURCES test_rt_water.cpp)

# -- test_rt_detail: the textures traced hits are coloured by, and their store.
wowee_add_test(test_rt_detail
    SOURCES test_rt_detail.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/rt_detail.cpp)

# -- test_rt_min_brightness: the Ray Tracing page's floor on the traced darkening.
wowee_add_test(test_rt_min_brightness
    SOURCES test_rt_min_brightness.cpp)

# ── test_rt_rays ─────────────────────────────────────────────
# Rays a pixel of each kind: one by default, held to 1-5.
wowee_add_test(test_rt_rays
    SOURCES test_rt_rays.cpp)

# ── test_eye_adaptation ──────────────────────────────────────
# Header-only: the eye's exposure under the ray traced lighting - one in
# daylight, part of the way elsewhere, quicker into the light than out.
wowee_add_test(test_eye_adaptation
    SOURCES test_eye_adaptation.cpp)
wowee_test_link_glm(test_eye_adaptation)

# ── test_rt_rigid_parts ──────────────────────────────────────
# Header-only: a skinned model cut into the pieces the ray tracer moves by
# their bones.
wowee_add_test(test_rt_rigid_parts
    SOURCES test_rt_rigid_parts.cpp)

# ── test_recording_size ──────────────────────────────────────
# Header-only: the size a screen recording is encoded at.
wowee_add_test(test_recording_size
    SOURCES test_recording_size.cpp)

# ── test_volumetric_fog_math ─────────────────────────────────
# Header-only: where the fog volume's cells are, against where the shaders
# look for them.
wowee_add_test(test_volumetric_fog_math
    SOURCES test_volumetric_fog_math.cpp)

# -- test_volumetric_light --
# The volumetric light's arithmetic, which its march shader mirrors, and the
# option's plumbing: the schema row, its German text, the settings file's
# key, and that no preset turns it on.
add_executable(test_volumetric_light
    test_volumetric_light.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_i18n.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_volumetric_light PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_volumetric_light SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_volumetric_light PRIVATE catch2_main)
wowee_test_link_glm(test_volumetric_light)
add_test(NAME volumetric_light COMMAND test_volumetric_light)
register_test_target(test_volumetric_light)

# -- test_m2_worker_lists --
# The M2 worker's per-frame walks: the ribbons from the list of instances that
# have any, the particles outside the view left out.
add_executable(test_m2_worker_lists
    test_m2_worker_lists.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_m2_worker_lists PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_worker_lists SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_worker_lists PRIVATE catch2_main)
add_test(NAME m2_worker_lists COMMAND test_m2_worker_lists)
register_test_target(test_m2_worker_lists)

# -- test_main_thread_update --
# The main thread's world update with less work each frame: events from a
# list per model, loop sounds from tables loaded once, twins placed only
# where they moved, folded lights counted when asked.
add_executable(test_main_thread_update
    test_main_thread_update.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_main_thread_update PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_main_thread_update SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_main_thread_update PRIVATE catch2_main)
add_test(NAME main_thread_update COMMAND test_main_thread_update)
register_test_target(test_main_thread_update)

# ── test_packed_time ─────────────────────────────────────────
# Header-only domain logic: the one uint32 that carries a whole date, which
# four separate readers in this tree got wrong in four different ways.
add_executable(test_packed_time
    test_packed_time.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_packed_time PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_packed_time SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_packed_time PRIVATE catch2_main)
add_test(NAME packed_time COMMAND test_packed_time)
register_test_target(test_packed_time)

# ── test_animation_ids ───────────────────────────────────────
add_executable(test_animation_ids
    test_animation_ids.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/rendering/animation/animation_ids.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
)
target_include_directories(test_animation_ids PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_animation_ids SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_animation_ids PRIVATE catch2_main)
add_test(NAME animation_ids COMMAND test_animation_ids)
register_test_target(test_animation_ids)

# ── test_rider_mount ─────────────────────────────────────────
# What the mount under a rider plays: its rider's unit's animations - a fall
# into water ends swimming - and what follows its one-shots.
wowee_add_test(test_rider_mount
    SOURCES test_rider_mount.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/animation/rider_mount.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/animation/base_animation.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/animation/mover_event.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/animation/upper_body.cpp)

# ── test_animation_data ──────────────────────────────────────
# AnimationData's fallbacks: what a model plays for an animation it lacks and
# what a unit of a tier is put in.
wowee_add_test(test_animation_data
    SOURCES test_animation_data.cpp)

# ── test_upper_body ──────────────────────────────────────────
# A unit's upper body on an animation of its own: whether it may differ from the
# body and where an animation asked goes.
wowee_add_test(test_upper_body
    SOURCES test_upper_body.cpp ${CMAKE_SOURCE_DIR}/src/rendering/animation/upper_body.cpp)

# ── test_cast_upper_body ─────────────────────────────────────
# Whatever a cast, a channel or a kit puts on a unit goes with it: every kind
# of start, on the body and the upper body, ended, stopped, interrupted.
wowee_add_test(test_cast_upper_body
    SOURCES test_cast_upper_body.cpp ${CMAKE_SOURCE_DIR}/src/rendering/animation/upper_body.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/animation/base_animation.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/animation/kit_animation.cpp)

# ── test_kit_animation ───────────────────────────────────────
# What a spell visual kit played on a unit does to its animation.
wowee_add_test(test_kit_animation
    SOURCES test_kit_animation.cpp ${CMAKE_SOURCE_DIR}/src/rendering/animation/kit_animation.cpp)

# ── test_base_animation ──────────────────────────────────────
# The animation a unit is in when nothing else is asked of it.
wowee_add_test(test_base_animation
    SOURCES test_base_animation.cpp ${CMAKE_SOURCE_DIR}/src/rendering/animation/base_animation.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/animation/upper_body.cpp)

# ── test_body_yaw ────────────────────────────────────────────
# The body yaw a unit is drawn at behind its facing, its spring and the shuffle
# it asks for turning on the spot.
wowee_add_test(test_body_yaw
    SOURCES test_body_yaw.cpp ${TEST_COMMON_SOURCES})

# ── test_jump_landing ────────────────────────────────────────
wowee_add_test(test_jump_landing
    SOURCES test_jump_landing.cpp ${TEST_COMMON_SOURCES})

# ── test_mover_event ─────────────────────────────────────────
# What the active player's own movement events do to its animation.
wowee_add_test(test_mover_event
    SOURCES test_mover_event.cpp ${CMAKE_SOURCE_DIR}/src/rendering/animation/mover_event.cpp)

# ── test_movement_fall_block ─────────────────────────────────
# The pitch, fall time and jump block after another unit's movement head.
wowee_add_packet_test(test_movement_fall_block)

# ── test_chat_filters ────────────────────────────────────────
add_executable(test_chat_filters
    test_chat_filters.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_chat_filters PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_chat_filters SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_chat_filters PRIVATE catch2_main)
add_test(NAME chat_filters COMMAND test_chat_filters)
register_test_target(test_chat_filters)

# ── test_nameplate_stacking ──────────────────────────────────
add_executable(test_nameplate_stacking
    test_nameplate_stacking.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_nameplate_stacking PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_nameplate_stacking SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_nameplate_stacking PRIVATE catch2_main)
add_test(NAME nameplate_stacking COMMAND test_nameplate_stacking)
register_test_target(test_nameplate_stacking)

# ── test_nameplate_cast_bar ──────────────────────────────────
add_executable(test_nameplate_cast_bar
    test_nameplate_cast_bar.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_nameplate_cast_bar PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_nameplate_cast_bar SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_nameplate_cast_bar PRIVATE catch2_main)
add_test(NAME nameplate_cast_bar COMMAND test_nameplate_cast_bar)
register_test_target(test_nameplate_cast_bar)

# ── test_combat_text_filter ──────────────────────────────────
add_executable(test_combat_text_filter
    test_combat_text_filter.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_combat_text_filter PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_combat_text_filter SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_combat_text_filter PRIVATE catch2_main)
add_test(NAME combat_text_filter COMMAND test_combat_text_filter)
register_test_target(test_combat_text_filter)

# ── test_unit_pointer ────────────────────────────────────────
wowee_add_test(test_unit_pointer
    SOURCES test_unit_pointer.cpp)

# ── test_threat_table ────────────────────────────────────────
wowee_add_test(test_threat_table
    SOURCES test_threat_table.cpp)

# ── test_indoor_shadows ──────────────────────────────────────
wowee_add_test(test_indoor_shadows
    SOURCES test_indoor_shadows.cpp)


# ── test_transport_components ────────────────────────────────
wowee_add_test(test_transport_components
    SOURCES test_transport_components.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/transport_clock_sync.cpp
            ${CMAKE_SOURCE_DIR}/src/game/transport_route_clock.cpp
            ${CMAKE_SOURCE_DIR}/src/game/transport_animator.cpp
            ${CMAKE_SOURCE_DIR}/src/math/spline.cpp)

# ── test_transport_route_clock ───────────────────────────────
# A transport's server path time on the steady clock: wrap-safe ms, the
# path-time modulo, and the resync's slew and snap.
wowee_add_test(test_transport_route_clock
    SOURCES test_transport_route_clock.cpp
            ${CMAKE_SOURCE_DIR}/src/game/transport_route_clock.cpp)

# ── test_ship_path ───────────────────────────────────────────
wowee_add_test(test_ship_path
    SOURCES test_ship_path.cpp
            ${CMAKE_SOURCE_DIR}/src/game/ship_path.cpp)

# ── test_world_map ────────────────────────────────────────────
wowee_add_test(test_world_map
    SOURCES test_world_map.cpp)

# ── test_shadow_bias ──────────────────────────────────────────
# The sun shadow map's depth bias in yards (U22). Header-only.
wowee_add_test(test_shadow_bias
    SOURCES test_shadow_bias.cpp)

# ── test_world_map_coordinate_projection ──────────────────────
wowee_add_test(test_world_map_coordinate_projection
    SOURCES test_world_map_coordinate_projection.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/coordinate_projection.cpp)

# ── test_landmark_rules ───────────────────────────────────────
# Which of AreaPOI's points a map lists, with which icon, and where Azeroth's
# map has them. Header-only.
wowee_add_test(test_landmark_rules
    SOURCES test_landmark_rules.cpp)

# ── test_world_map_map_resolver ───────────────────────────────
wowee_add_test(test_world_map_map_resolver
    SOURCES test_world_map_map_resolver.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/map_resolver.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/coordinate_projection.cpp
            ${TEST_COMMON_SOURCES})

# ── test_world_map_open ───────────────────────────────────────
wowee_add_test(test_world_map_open
    SOURCES test_world_map_open.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/map_resolver.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/coordinate_projection.cpp
            ${TEST_COMMON_SOURCES})

# ── test_world_map_view_state_machine ─────────────────────────
wowee_add_test(test_world_map_view_state_machine
    SOURCES test_world_map_view_state_machine.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/view_state_machine.cpp)

# ── test_world_map_exploration_state ──────────────────────────
wowee_add_test(test_world_map_exploration_state
    SOURCES test_world_map_exploration_state.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/exploration_state.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/coordinate_projection.cpp)

# ── test_world_map_zone_metadata ──────────────────────────────
wowee_add_test(test_world_map_zone_metadata
    SOURCES test_world_map_zone_metadata.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/world_map/zone_metadata.cpp)

# ── test_text_wrap ───────────────────────────────────────────
add_executable(test_text_wrap
    test_text_wrap.cpp
    test_text_wrap_indent.cpp
)
target_include_directories(test_text_wrap PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_text_wrap SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_text_wrap PRIVATE catch2_main)
add_test(NAME text_wrap COMMAND test_text_wrap)
register_test_target(test_text_wrap)

# ── test_text_markup ─────────────────────────────────────────
add_executable(test_text_markup
    test_text_markup.cpp
)
target_include_directories(test_text_markup PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_text_markup SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_text_markup PRIVATE catch2_main)
add_test(NAME text_markup COMMAND test_text_markup)
register_test_target(test_text_markup)

# ── test_simple_html ─────────────────────────────────────────
add_executable(test_simple_html
    test_simple_html.cpp
)
target_include_directories(test_simple_html PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_simple_html SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_simple_html PRIVATE catch2_main)
add_test(NAME simple_html COMMAND test_simple_html)
register_test_target(test_simple_html)

# ── test_link_hit ────────────────────────────────────────────
add_executable(test_link_hit
    test_link_hit.cpp
)
target_include_directories(test_link_hit PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_link_hit SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_link_hit PRIVATE catch2_main)
add_test(NAME link_hit COMMAND test_link_hit)
register_test_target(test_link_hit)

# ── test_minimap_projection ──────────────────────────────────
add_executable(test_minimap_projection
    test_minimap_projection.cpp
)
target_include_directories(test_minimap_projection PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_minimap_projection SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_minimap_projection PRIVATE catch2_main)
wowee_test_link_glm(test_minimap_projection)
add_test(NAME minimap_projection COMMAND test_minimap_projection)
register_test_target(test_minimap_projection)
register_test_target(test_text_wrap)

# ── test_chat_markup_parser ──────────────────────────────────
add_executable(test_chat_markup_parser
    test_chat_markup_parser.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/ui/chat/chat_markup_parser.cpp
)
target_include_directories(test_chat_markup_parser PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_chat_markup_parser SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_chat_markup_parser PRIVATE catch2_main)
add_test(NAME chat_markup_parser COMMAND test_chat_markup_parser)
register_test_target(test_chat_markup_parser)

# ── test_font_em_scale ───────────────────────────────────────
# The head/hhea read that makes a font height mean an em, as FrameXML means it,
# rather than the ascender-to-descender span ImGui fits into it. Absolute byte
# offsets into a file this client did not write, so they are pinned.
add_executable(test_font_em_scale
    test_font_em_scale.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/interface_fonts.cpp
)
target_include_directories(test_font_em_scale PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_font_em_scale SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_font_em_scale PRIVATE catch2_main imgui)
add_test(NAME font_em_scale COMMAND test_font_em_scale)
register_test_target(test_font_em_scale)

# ── test_quest_text ──────────────────────────────────────────
# Which of a quest's five strings holds the line a finished quest shows. The
# pick used to be "whichever is longer", which answered a different question.
wowee_add_test(test_quest_text SOURCES test_quest_text.cpp)

# The tracked-achievement list and the trackedAchievements CVar it is saved in.
wowee_add_test(test_achievement_tracking SOURCES test_achievement_tracking.cpp)

# The camera CVars' registered ranges, which SetCVar and the console enforce.
wowee_add_test(test_camera_cvar_ranges SOURCES test_camera_cvar_ranges.cpp)

# The auction house's getAll interval and the selection kept per list.
wowee_add_test(test_auction_query_gate SOURCES test_auction_query_gate.cpp)

# What becomes of a letter from an ignored player.
wowee_add_test(test_mail_ignore SOURCES test_mail_ignore.cpp)

# ── test_interface_text_lines ────────────────────────────────
# How many lines a label takes, measured on demand rather than read off the
# last frame. The quest tracker sizes every row from that answer, and a stale
# zero drew each wrapped objective over the row beneath it.
add_executable(test_interface_text_lines
    test_interface_text_lines.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/interface_fonts.cpp
)
target_include_directories(test_interface_text_lines PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_interface_text_lines SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_interface_text_lines PRIVATE catch2_main imgui)
add_test(NAME interface_text_lines COMMAND test_interface_text_lines)
register_test_target(test_interface_text_lines)

# ── test_npc_flags ───────────────────────────────────────────
# UNIT_NPC_FLAGS bit by bit. A wrong one is invisible - the mask just always
# answers no - and NPC_FLAG_VENDOR was 0x04, a bit nothing sets, so no merchant
# ever read as one.
wowee_add_test(test_npc_flags SOURCES test_npc_flags.cpp)

# ── test_npc_interaction ─────────────────────────────────────
# A right-click past the NPC hellos: the spell click and a group member's
# vehicle, after every hello flag.
wowee_add_test(test_npc_interaction SOURCES test_npc_interaction.cpp)

# ── test_tutorials ───────────────────────────────────────────
# The tutorial pop-outs' two bit sets and the session's seen list..the client
# keep them.
wowee_add_test(test_tutorials SOURCES test_tutorials.cpp)

# ── test_pet_action_bar ──────────────────────────────────────
# The pet bar's ten slots as the client moves actions between them.
wowee_add_test(test_pet_action_bar SOURCES test_pet_action_bar.cpp)

# ── test_spell_rank ──────────────────────────────────────────
# A spell's name to the spell it casts, and the book's order, as the spellbook
# reads rank texts in any language.
wowee_add_test(test_spell_rank SOURCES test_spell_rank.cpp)

# ── test_missile_trajectory ──────────────────────────────────
# The aimed trajectory cast's solver: the pitch, speed and facing a vehicle's
# shot leaves with, and where its stepped path meets the world.
wowee_add_test(test_missile_trajectory SOURCES test_missile_trajectory.cpp
               ${CMAKE_SOURCE_DIR}/src/game/chat_language.cpp)

# ── test_vehicle_aim_arc ─────────────────────────────────────
# A vehicle's aim preview: when it shows, which spell's path, the path's points,
# the strip and the ground texture's turn.
wowee_add_test(test_vehicle_aim_arc SOURCES test_vehicle_aim_arc.cpp
               ${CMAKE_SOURCE_DIR}/src/game/chat_language.cpp)

# ── test_missile_collision ───────────────────────────────────
# A siege missile meeting a unit on its way: the path from above, each unit's
# sphere, which units a row meets and how they are measured, and the step's
# trace.
wowee_add_test(test_missile_collision SOURCES test_missile_collision.cpp)

# ── test_missile_packets ─────────────────────────────────────
# CMSG_UPDATE_MISSILE_TRAJECTORY and CMSG_UPDATE_PROJECTILE_POSITION.
wowee_add_packet_test(test_missile_packets)

# ── test_override_bindings ───────────────────────────────────
# SetOverrideBinding's store: priority first, then the newest, per owner.
wowee_add_test(test_override_bindings SOURCES test_override_bindings.cpp)

# ── test_inventory_alerts ────────────────────────────────────
# The durability figure's alerts: low, broken, the ammunition.
wowee_add_test(test_inventory_alerts SOURCES test_inventory_alerts.cpp)

# ── test_totem_bar ───────────────────────────────────────────
# The totem bar's element lists and slots.
wowee_add_test(test_totem_bar SOURCES test_totem_bar.cpp)

# ── test_scene_pick ──────────────────────────────────────────
# Which of ScenePick's answers a caller wants. closestGuid and resolve()
# disagree exactly where a wide object stands beside an NPC, which is where the
# vendor cursor was asking the wrong one.
wowee_add_test(test_scene_pick SOURCES test_scene_pick.cpp)

# ── test_aura_vision ─────────────────────────────────────────
# Header-only: which auras on a unit the player is shown, by the aura vision
# their detection or their spell asks for and the player's.
wowee_add_test(test_aura_vision SOURCES test_aura_vision.cpp)

# ── test_ray_mesh ────────────────────────────────────────────
# Header-only: a pick ray against a skinned model's triangles, and which of
# two units standing in one another is in front at the pointer.
wowee_add_test(test_ray_mesh SOURCES test_ray_mesh.cpp)

# ── test_plural_escape ───────────────────────────────────────
# WoW's |4singular:plural; escape, which nothing resolved - so the logout
# prompt read "5 |4Second:Seconds; until logout" and seventy-four other
# strings did the same.
add_executable(test_plural_escape
    test_plural_escape.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/plural_escape.cpp
)
target_include_directories(test_plural_escape PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_plural_escape SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_plural_escape PRIVATE catch2_main)
add_test(NAME plural_escape COMMAND test_plural_escape)
register_test_target(test_plural_escape)

# ── test_macro_evaluator ─────────────────────────────────────
add_executable(test_macro_evaluator
    test_macro_evaluator.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/ui/chat/macro_evaluator.cpp
)
target_include_directories(test_macro_evaluator PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_macro_evaluator SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_macro_evaluator PRIVATE catch2_main)
add_test(NAME macro_evaluator COMMAND test_macro_evaluator)
register_test_target(test_macro_evaluator)


# ── test_gm_commands ─────────────────────────────────────────
add_executable(test_gm_commands
    test_gm_commands.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_gm_commands PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_gm_commands SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_gm_commands PRIVATE catch2_main)
add_test(NAME gm_commands COMMAND test_gm_commands)
register_test_target(test_gm_commands)

# ── test_open_formats ────────────────────────────────────────
wowee_add_test(test_open_formats
    SOURCES test_open_formats.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_building.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_collision.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_terrain_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_open_format_emitter ─────────────────────────────────
# Locks in the asset_extract → wowee open-format conversion path.
add_executable(test_open_format_emitter
    test_open_format_emitter.cpp
    ${CMAKE_SOURCE_DIR}/tools/asset_extract/open_format_emitter.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
    ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp  # adt_loader times its parse
    ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_model.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_building.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_collision.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_open_format_emitter PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}
)
target_include_directories(test_open_format_emitter SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_open_format_emitter PRIVATE catch2_main)
wowee_test_link_glm(test_open_format_emitter)
add_test(NAME open_format_emitter COMMAND test_open_format_emitter)
register_test_target(test_open_format_emitter)

# ── test_frame_pacer ─────────────────────────────────────────
# Frame timing at 144Hz, where a millisecond is a seventh of the budget.
wowee_add_test(test_frame_pacer
    SOURCES test_frame_pacer.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_pacer.cpp
            ${TEST_COMMON_SOURCES})
if(WIN32)
    # Same winmm the client links, for the same two timer calls.
    target_link_libraries(test_frame_pacer PRIVATE winmm)
endif()

# ── test_update_check ────────────────────────────────────────
# Version ordering for the update notice. No network: the ordering is the
# part that decides whether anybody is told anything.
add_executable(test_update_check
    test_update_check.cpp
    ${CMAKE_SOURCE_DIR}/src/core/update_check.cpp
    ${CMAKE_SOURCE_DIR}/src/core/https_get.cpp
    ${CMAKE_SOURCE_DIR}/src/core/tls_trust.cpp
    ${CMAKE_SOURCE_DIR}/src/core/config_paths.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_update_check PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/generated   # version.hpp, written by wowee_version
)
if(TARGET wowee_version)
    add_dependencies(test_update_check wowee_version)
endif()
target_include_directories(test_update_check SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_update_check PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
wowee_test_link_tls_trust(test_update_check)
wowee_test_link_glm(test_update_check)
add_test(NAME update_check COMMAND test_update_check)
register_test_target(test_update_check)

# ── test_tls_trust ───────────────────────────────────────────
# The trust store the HTTPS clients verify against. The streaming data mode
# never started on a phone because OpenSSL's default paths hold no roots
# there; the verifier hand-off iOS now uses and the certificate folders
# Android is read from are pinned here, with a handshake in memory.
wowee_add_test(test_tls_trust
    SOURCES test_tls_trust.cpp
            ${CMAKE_SOURCE_DIR}/src/core/tls_trust.cpp)
target_link_libraries(test_tls_trust PRIVATE OpenSSL::SSL OpenSSL::Crypto)
wowee_test_link_tls_trust(test_tls_trust)

# ── test_data_stream_choice ──────────────────────────────────
# The streaming server kept between starts, and which starts stream: the iOS
# app came back to its data screen after every restart with the server's
# fields filled in.
wowee_add_test(test_data_stream_choice
    SOURCES test_data_stream_choice.cpp
            ${CMAKE_SOURCE_DIR}/src/core/config_paths.cpp
            ${TEST_COMMON_SOURCES})

# ── test_realm_patches ───────────────────────────────────────
# What a realm may name and where its archives may land. No network: the
# naming and the parsing are the part that decides whether a manifest can
# reach outside the directory its realm was given.
add_executable(test_realm_patches
    test_realm_patches.cpp
    ${CMAKE_SOURCE_DIR}/src/core/realm_patches.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_realm_patches PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}
)
target_include_directories(test_realm_patches SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_realm_patches PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
wowee_test_link_glm(test_realm_patches)
add_test(NAME realm_patches COMMAND test_realm_patches)
register_test_target(test_realm_patches)

# ── test_extract_progress ────────────────────────────────────
# Extraction is the long stage of a build, and the only one that can say how
# far through it is. Needs StormLib: it builds a real archive to extract.
if(STORMLIB_LIBRARY AND STORMLIB_INCLUDE_DIR)
    add_executable(test_extract_progress
        test_extract_progress.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/extractor.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/loose_movies.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/path_mapper.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/manifest_writer.cpp
        ${CMAKE_SOURCE_DIR}/tools/asset_extract/open_format_emitter.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/dds_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
        ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp  # adt_loader times its parse
        ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_model.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_building.cpp
        ${CMAKE_SOURCE_DIR}/src/pipeline/wowee_collision.cpp
        ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp
        ${TEST_COMMON_SOURCES}
    )
    target_include_directories(test_extract_progress PRIVATE
        ${TEST_INCLUDE_DIRS}
        ${CMAKE_SOURCE_DIR}
        ${STORMLIB_INCLUDE_DIR}
    )
    target_include_directories(test_extract_progress SYSTEM PRIVATE
        ${TEST_SYSTEM_INCLUDE_DIRS}
        ${CMAKE_SOURCE_DIR}/extern/nlohmann
    )
    target_link_libraries(test_extract_progress PRIVATE catch2_main)
    wowee_test_link_glm(test_extract_progress)
    wowee_link_stormlib(test_extract_progress)
    # The one test that can skip its whole body: on Linux the archive it
    # writes to set itself up aborts inside Ubuntu's StormLib, so the case
    # SKIPs. Catch2 then exits 4 for "no tests ran" and ctest called that a
    # failure. Only this test needs the flag, and only this test gets it -
    # elsewhere an empty run is a test that lost its cases, which should fail.
    add_test(NAME extract_progress
             COMMAND test_extract_progress --allow-running-no-tests)
    register_test_target(test_extract_progress)
endif()

# ── test_camera ──────────────────────────────────────────────
wowee_add_test(test_camera
    SOURCES test_camera.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/camera.cpp
            ${TEST_COMMON_SOURCES})

# ── test_motion_history ──────────────────────────────────────
# The temporal upscaler's motion vectors: the jitter against Camera::setJitter,
# the matrices the vectors are made with, and when the history starts over.
wowee_add_test(test_motion_history
    SOURCES test_motion_history.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/camera.cpp
            ${TEST_COMMON_SOURCES})

# ── test_upscaler_setting ────────────────────────────────────
# The "upscaler" setting: a saved file's older keys read into it (an old
# upscaling_mode=2 is FSR, never the new XeSS), its row, and a choice the
# device cannot run greyed and refused.
wowee_add_test(test_upscaler_setting
    SOURCES test_upscaler_setting.cpp
            ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
            ${TEST_COMMON_SOURCES})

# ── test_xess_runtime ────────────────────────────────────────
# XeSS loaded at run time: unavailable with a reason where its DLL is not,
# the DLL and licence beside the executable, the mip bias in the shaders.
wowee_add_test(test_xess_runtime
    SOURCES test_xess_runtime.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/xess_runtime.cpp
            ${TEST_COMMON_SOURCES})

# ── test_fsr3_upscaler ───────────────────────────────────────
# FSR 3.1 from the vendored SDK without a GPU: the jitter is AMD's sequence,
# and every shader the upscaler can ask for under WoWee's flags is there and
# needs nothing of the device beyond what VkContext enables.
wowee_add_test(test_fsr3_upscaler
    SOURCES test_fsr3_upscaler.cpp
            ${TEST_COMMON_SOURCES})
target_link_libraries(test_fsr3_upscaler PRIVATE wowee_fsr3_upscaler)
target_include_directories(test_fsr3_upscaler SYSTEM PRIVATE ${WOWEE_FSR3_INTERNAL_INCLUDE})

# ── test_install_probe ───────────────────────────────────────
# Which folder the archives are in, given whatever somebody pointed at. Links
# the probe alone: it is deliberately free of the extractor and the MPQ
# library, because the question is about directories.
add_executable(test_install_probe
    test_install_probe.cpp
    ${CMAKE_SOURCE_DIR}/tools/asset_manager/install_probe.cpp)
target_include_directories(test_install_probe PRIVATE ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/asset_manager)
target_include_directories(test_install_probe SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_install_probe PRIVATE catch2_main)
add_test(NAME install_probe COMMAND test_install_probe)
register_test_target(test_install_probe)

# ── test_gamepad ─────────────────────────────────────────────
# The stick arithmetic and the binding table. The table sits in its own file
# for exactly this reason: what applies it drives the camera and ImGui, and
# none of that is needed to ask whether a button has been bound twice.
add_executable(test_gamepad
    test_gamepad.cpp
    ${CMAKE_SOURCE_DIR}/src/core/gamepad.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/gamepad_bindings.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_gamepad PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_gamepad SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_gamepad PRIVATE catch2_main SDL3::SDL3)
wowee_test_link_glm(test_gamepad)
add_test(NAME gamepad COMMAND test_gamepad)
register_test_target(test_gamepad)

# ── test_touch_zones ─────────────────────────────────────────
# Header-only: which half of the safe area a thumb landed in, and how far a held
# camera stick turns the view. TouchControls applies them to events and the
# camera, which need a phone.
wowee_add_test(test_touch_zones SOURCES test_touch_zones.cpp)

# ── test_touch_press ─────────────────────────────────────────
# Header-only: what the left button SDL makes of the first finger becomes - a
# tap's click, a push's press, or nothing at all for a long press (a right
# click alone). TouchControls applies it to SDL's events, ImGui and core::Input.
wowee_add_test(test_touch_press SOURCES test_touch_press.cpp)

# ── test_client_ui_press ─────────────────────────────────────
# Header-only (T630): a press that went down over one of the client's own
# ImGui windows stays hidden from the FrameXML interface until it comes up.
wowee_add_test(test_client_ui_press SOURCES test_client_ui_press.cpp)

# ── test_camera_pivot ────────────────────────────────────────
# Header-only: the pivot arithmetic is a static member, so this needs SDL3's
# headers (camera_controller.hpp includes them) but none of its symbols.
add_executable(test_camera_pivot test_camera_pivot.cpp ${TEST_COMMON_SOURCES})
target_include_directories(test_camera_pivot PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_camera_pivot SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_camera_pivot PRIVATE catch2_main SDL3::SDL3)
wowee_test_link_glm(test_camera_pivot)
add_test(NAME camera_pivot COMMAND test_camera_pivot)
register_test_target(test_camera_pivot)

# ── test_gltf_terrain_bin ────────────────────────────────────
# The BIN chunk of a terrain .glb, packed byte for byte by two exporters.
# Checked against the glTF 2.0 layout rather than against the old code.
add_executable(test_gltf_terrain_bin
    test_gltf_terrain_bin.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_gltf_terrain_bin PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_gltf_terrain_bin SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_gltf_terrain_bin PRIVATE catch2_main)
wowee_test_link_glm(test_gltf_terrain_bin)
add_test(NAME gltf_terrain_bin COMMAND test_gltf_terrain_bin)
register_test_target(test_gltf_terrain_bin)

# ── test_editor_units (SQL escape, quest validation, …) ─────
add_executable(test_editor_units
    test_editor_units.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/sql_exporter.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/npc_spawner.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/quest_editor.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/content_pack.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/editor_brush.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/object_placer.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_editor_units PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_editor_units SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_editor_units PRIVATE catch2_main)
# npc_spawner.hpp pulls in <glm/glm.hpp>; link it when available so the
# test target builds on hosts where glm is system-installed (Homebrew etc).
wowee_test_link_glm(test_editor_units)
add_test(NAME editor_units COMMAND test_editor_units)
register_test_target(test_editor_units)
register_test_target(test_editor_units)

# ── test_expansion_profile ──────────────────────────────────
add_executable(test_expansion_profile
    test_expansion_profile.cpp
    ${CMAKE_SOURCE_DIR}/src/game/expansion_profile.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_expansion_profile PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_expansion_profile SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_expansion_profile PRIVATE catch2_main)
add_test(NAME expansion_profile COMMAND test_expansion_profile)
register_test_target(test_expansion_profile)

# ── test_buff_bar_layout ────────────────────────────────────
# Header-only layout arithmetic - no ImGui needed.
add_executable(test_buff_bar_layout
    test_buff_bar_layout.cpp
)
target_include_directories(test_buff_bar_layout PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_buff_bar_layout SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_buff_bar_layout PRIVATE catch2_main)
add_test(NAME buff_bar_layout COMMAND test_buff_bar_layout)
register_test_target(test_buff_bar_layout)

# ── test_dbc_layouts ────────────────────────────────────────
# Reads the layout files shipped in Data/expansions, so it needs the source dir.
add_executable(test_dbc_layouts
    test_dbc_layouts.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
)
target_include_directories(test_dbc_layouts PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_dbc_layouts SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_dbc_layouts PRIVATE catch2_main)
add_test(NAME dbc_layouts COMMAND test_dbc_layouts)
register_test_target(test_dbc_layouts)

# ── test_update_field_table ─────────────────────────────────
add_executable(test_update_field_table
    test_update_field_table.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/game/update_field_table.cpp
)
target_include_directories(test_update_field_table PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_update_field_table SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_update_field_table PRIVATE catch2_main)
add_test(NAME update_field_table COMMAND test_update_field_table)
register_test_target(test_update_field_table)

# ── test_pet_action ─────────────────────────────────────────
add_executable(test_pet_action
    test_pet_action.cpp
)
target_include_directories(test_pet_action PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_pet_action SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_pet_action PRIVATE catch2_main)
add_test(NAME pet_action COMMAND test_pet_action)
register_test_target(test_pet_action)

# ── test_spell_history ──────────────────────────────────────
add_executable(test_spell_history
    test_spell_history.cpp
)
target_include_directories(test_spell_history PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_history SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_spell_history PRIVATE catch2_main)
add_test(NAME spell_history COMMAND test_spell_history)
register_test_target(test_spell_history)

# ── test_rune_state ─────────────────────────────────────────
add_executable(test_rune_state
    test_rune_state.cpp
)
target_include_directories(test_rune_state PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_rune_state SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_rune_state PRIVATE catch2_main)
add_test(NAME rune_state COMMAND test_rune_state)
register_test_target(test_rune_state)

# ── test_spell_unit_target ──────────────────────────────────
add_executable(test_spell_unit_target
    test_spell_unit_target.cpp
)
target_include_directories(test_spell_unit_target PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_unit_target SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_spell_unit_target PRIVATE catch2_main)
add_test(NAME spell_unit_target COMMAND test_spell_unit_target)
register_test_target(test_spell_unit_target)

# ── test_cast_checks ────────────────────────────────────────
add_executable(test_cast_checks
    test_cast_checks.cpp
)
target_include_directories(test_cast_checks PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_cast_checks SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_cast_checks PRIVATE catch2_main)
add_test(NAME cast_checks COMMAND test_cast_checks)
register_test_target(test_cast_checks)

# ── test_dispel_check ───────────────────────────────────────
# Dispels and spellsteals with nothing to remove.
wowee_add_test(test_dispel_check
    SOURCES test_dispel_check.cpp)

# ── test_destructible_state ─────────────────────────────────
# A destructible building's flags: hits, state changes, the fall through.
wowee_add_test(test_destructible_state
    SOURCES test_destructible_state.cpp)

# ── test_world_text ─────────────────────────────────────────
# The floating text over units: the kinds, their fade, pop, rise and size, the
# screen clamp and the rank badge.
wowee_add_test(test_world_text
    SOURCES test_world_text.cpp)

# ── test_chat_profanity ─────────────────────────────────────
add_executable(test_chat_profanity
    test_chat_profanity.cpp
    ${CMAKE_SOURCE_DIR}/src/game/chat_profanity.cpp
)
target_include_directories(test_chat_profanity PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_chat_profanity SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_chat_profanity PRIVATE catch2_main)
add_test(NAME chat_profanity COMMAND test_chat_profanity)
register_test_target(test_chat_profanity)

# ── test_chat_language ──────────────────────────────────────
add_executable(test_chat_language
    test_chat_language.cpp
    ${CMAKE_SOURCE_DIR}/src/game/chat_language.cpp
)
target_include_directories(test_chat_language PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_chat_language SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_chat_language PRIVATE catch2_main)
add_test(NAME chat_language COMMAND test_chat_language)
register_test_target(test_chat_language)

# ── test_gem_conditions ─────────────────────────────────────
add_executable(test_gem_conditions
    test_gem_conditions.cpp
    ${CMAKE_SOURCE_DIR}/src/game/gem_conditions.cpp
)
target_include_directories(test_gem_conditions PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_gem_conditions SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_gem_conditions PRIVATE catch2_main)
add_test(NAME gem_conditions COMMAND test_gem_conditions)
register_test_target(test_gem_conditions)

# ── test_game_object_use ────────────────────────────────────
add_executable(test_game_object_use
    test_game_object_use.cpp
)
target_include_directories(test_game_object_use PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_game_object_use SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_game_object_use PRIVATE catch2_main)
add_test(NAME game_object_use COMMAND test_game_object_use)
register_test_target(test_game_object_use)

# ── test_cast_spells ────────────────────────────────────────
add_executable(test_cast_spells
    test_cast_spells.cpp
)
target_include_directories(test_cast_spells PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_cast_spells SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_cast_spells PRIVATE catch2_main)
wowee_test_link_glm(test_cast_spells)
add_test(NAME cast_spells COMMAND test_cast_spells)
register_test_target(test_cast_spells)

# ── test_go_interaction_anim ────────────────────────────────
add_executable(test_go_interaction_anim
    test_go_interaction_anim.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
)
target_include_directories(test_go_interaction_anim PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_go_interaction_anim SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_go_interaction_anim PRIVATE catch2_main)
add_test(NAME go_interaction_anim COMMAND test_go_interaction_anim)
register_test_target(test_go_interaction_anim)

# ── test_unit_reaction ──────────────────────────────────────
add_executable(test_unit_reaction
    test_unit_reaction.cpp
)
target_include_directories(test_unit_reaction PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_unit_reaction SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_unit_reaction PRIVATE catch2_main)
add_test(NAME unit_reaction COMMAND test_unit_reaction)
register_test_target(test_unit_reaction)

# ── test_spell_classification ───────────────────────────────
add_executable(test_spell_classification
    test_spell_classification.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_spell_classification PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_classification SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_spell_classification PRIVATE catch2_main)
add_test(NAME spell_classification COMMAND test_spell_classification)
register_test_target(test_spell_classification)

# ── test_realm_list ─────────────────────────────────────────
add_executable(test_realm_list
    test_realm_list.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/auth_packets.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/auth_opcodes.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/crypto.cpp
    ${CMAKE_SOURCE_DIR}/src/auth/big_num.cpp
)
target_include_directories(test_realm_list PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_realm_list SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_realm_list PRIVATE catch2_main OpenSSL::SSL OpenSSL::Crypto)
add_test(NAME realm_list COMMAND test_realm_list)
register_test_target(test_realm_list)

# ── test_quest_query_layout ─────────────────────────────────
# Where the strings start in the quest query response. Pure arithmetic against
# a body built the way the server writes it: reading from the wrong offset does
# not fail, it hands back the next string along and shifts everything after it.
add_executable(test_quest_query_layout test_quest_query_layout.cpp)
target_include_directories(test_quest_query_layout PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_quest_query_layout SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_quest_query_layout PRIVATE catch2_main)
wowee_test_link_glm(test_quest_query_layout)
add_test(NAME quest_query_layout COMMAND test_quest_query_layout)
register_test_target(test_quest_query_layout)

# ── test_quest_rewards ──────────────────────────────────────
wowee_add_packet_test(test_quest_rewards)

# ── test_inventory_sort ─────────────────────────────────────
add_executable(test_inventory_sort
    test_inventory_sort.cpp
    ${CMAKE_SOURCE_DIR}/src/game/inventory.cpp
    ${TEST_COMMON_SOURCES}
)
target_include_directories(test_inventory_sort PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_inventory_sort SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_inventory_sort PRIVATE catch2_main)
add_test(NAME inventory_sort COMMAND test_inventory_sort)
register_test_target(test_inventory_sort)

# ── test_quest_progress ─────────────────────────────────────
add_executable(test_quest_progress
    test_quest_progress.cpp
)
target_include_directories(test_quest_progress PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_quest_progress SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_quest_progress PRIVATE catch2_main)
add_test(NAME quest_progress COMMAND test_quest_progress)
register_test_target(test_quest_progress)

# ── test_quest_objective_lines ──────────────────────────────
# The objective list opens with the quest's EndText, not its objectives text.
add_executable(test_quest_objective_lines
    test_quest_objective_lines.cpp
)
target_include_directories(test_quest_objective_lines PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_quest_objective_lines SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_quest_objective_lines PRIVATE catch2_main)
wowee_test_link_glm(test_quest_objective_lines)
add_test(NAME quest_objective_lines COMMAND test_quest_objective_lines)
register_test_target(test_quest_objective_lines)

# ── ASAN / UBSan for test targets ────────────────────────────
if(WOWEE_ENABLE_ASAN AND NOT MSVC)
    foreach(_t IN LISTS ALL_TEST_TARGETS)
        target_compile_options(${_t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${_t} PRIVATE -fsanitize=address,undefined)
    endforeach()
    # catch2_main must also be compiled with the same flags
    target_compile_options(catch2_main PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(catch2_main PRIVATE -fsanitize=address,undefined)
    # ...and so must wowee_test_common, for the same reason: its objects are
    # linked straight into the sanitized test executables, and mixing
    # instrumented and uninstrumented objects is how ASAN starts reporting
    # nonsense.
    target_compile_options(wowee_test_common PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    message(STATUS "Test targets: ASAN + UBSan ENABLED")
endif()

# ── test_m2_classifier_foliage ───────────────────────────────
# Pins the wind-sway classification against substring collisions: foliage
# tokens are matched inside concatenated names, so "thorn" landed inside
# Stranglethorn and made every troll ruin sway like a tree.
wowee_add_test(test_m2_classifier_foliage
    SOURCES test_m2_classifier_foliage.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp)

# ── test_helper_creature_models ─────────────────────────────
# The deliberately invisible creatures scripts hang effects on. The list was
# written out twice in the spawner and named only invisiblestalker, so
# invisibleman and the World\\Scale measuring boxes stood in the world as
# solid objects.
wowee_add_test(test_helper_creature_models
    SOURCES test_helper_creature_models.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp)

# ── test_particle_density_floor ─────────────────────────────
# Particle density against the floor that holds a flame together. Applying
# the setting after the floor instead of before it takes every candle in the
# world out at the lowest setting.
wowee_add_test(test_particle_density_floor
    SOURCES test_particle_density_floor.cpp)

# ── test_m2_star_layer ──────────────────────────────────────
# Which batch of a sky model is its stars. The clouds, planets and nebulae
# of the same dome sit in the same directory, one texture holds both stars
# and clouds, and a floor doodad in Ulduar is named for stars without being
# a sky - so suppressing the wrong one deletes the sky instead of its stars.
wowee_add_test(test_m2_star_layer
    SOURCES test_m2_star_layer.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp)

# ── test_calendar_packet ────────────────────────────────────
add_executable(test_calendar_packet
    test_calendar_packet.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/network/packet.cpp
    ${CMAKE_SOURCE_DIR}/src/game/calendar_data.cpp
)
target_include_directories(test_calendar_packet PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_calendar_packet SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_calendar_packet PRIVATE catch2_main SDL3::SDL3 ZLIB::ZLIB
                                                 OpenSSL::SSL OpenSSL::Crypto)
wowee_test_link_glm(test_calendar_packet)
if(TARGET Vulkan::Vulkan)
    target_link_libraries(test_calendar_packet PRIVATE Vulkan::Vulkan)
endif()
add_test(NAME calendar_packet COMMAND test_calendar_packet)
register_test_target(test_calendar_packet)

# ── test_calendar_month ─────────────────────────────────────
add_executable(test_calendar_month test_calendar_month.cpp)
target_include_directories(test_calendar_month PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_calendar_month SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_calendar_month PRIVATE catch2_main)
add_test(NAME calendar_month COMMAND test_calendar_month)
register_test_target(test_calendar_month)

# ── test_catalog_entry_key ───────────────────────────────────
# Which field of a catalog entry is its id. Four commands guessed it from the
# field's name and disagreed; the format table now declares it. The oracle is
# each format's own --info handler, so the test reads the editor sources.
add_executable(test_catalog_entry_key
    test_catalog_entry_key.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/cli_format_table.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_catalog_entry_key PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_catalog_entry_key SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_catalog_entry_key PRIVATE catch2_main)
add_test(NAME catalog_entry_key COMMAND test_catalog_entry_key)
register_test_target(test_catalog_entry_key)

# ── test_catalog_subprocess ──────────────────────────────────
# How the catalog searches reach a file: they re-invoke this executable with
# the format's --info flag. Four commands carried the same four steps. The
# oracle for the quoting is POSIX sh, which the test runs.
add_executable(test_catalog_subprocess
    test_catalog_subprocess.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_catalog_subprocess PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_catalog_subprocess SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/nlohmann
)
target_link_libraries(test_catalog_subprocess PRIVATE catch2_main)
add_test(NAME catalog_subprocess COMMAND test_catalog_subprocess)
register_test_target(test_catalog_subprocess)

# ── test_cli_paths ───────────────────────────────────────────
# Finding the files of one format under a directory. Eleven commands walked
# the tree themselves for .wom alone. The oracle is a tree the test writes.
add_executable(test_cli_paths
    test_cli_paths.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_cli_paths PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_cli_paths SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_cli_paths PRIVATE catch2_main)
add_test(NAME cli_paths COMMAND test_cli_paths)
register_test_target(test_cli_paths)

# ── test_obj_parse ───────────────────────────────────────────
# Reading a Wavefront OBJ, which two importers each implemented. The oracle
# is the OBJ format: 1-based indices, negative indices relative to the pool
# as it stands, and three independently indexed pools.
add_executable(test_obj_parse
    test_obj_parse.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_obj_parse PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_obj_parse SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
)
target_link_libraries(test_obj_parse PRIVATE catch2_main)
wowee_test_link_glm(test_obj_parse)
add_test(NAME obj_parse COMMAND test_obj_parse)
register_test_target(test_obj_parse)

# ── test_model_bounds ────────────────────────────────────────
# The box and radius a .wom carries. Eighteen places computed them three
# different ways. The oracle is what the field means: M2Loader sets it from
# the M2 header's boundingRadius, measured from the model origin.
wowee_add_test(test_model_bounds
    SOURCES test_model_bounds.cpp
            ${TEST_COMMON_SOURCES})

# ── test_format_lookup ───────────────────────────────────────
# Finding a format by extension, which three commands each implemented.
# --fix-magic renames on the answer. The oracle is the table itself: every
# row's extension has to find that row.
add_executable(test_format_lookup
    test_format_lookup.cpp
    ${CMAKE_SOURCE_DIR}/tools/editor/cli_format_table.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_format_lookup PRIVATE
    ${TEST_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/tools/editor
)
target_include_directories(test_format_lookup SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_format_lookup PRIVATE catch2_main)
add_test(NAME format_lookup COMMAND test_format_lookup)
register_test_target(test_format_lookup)

# ── test_asset_token_name ────────────────────────────────────
# Which part of an asset path a token check may read. A directory name
# poisons every token under it: Item/TextureComponents/LegLowerTexture
# spells "glow", so every leg and boot texture was being colour-keyed.
wowee_add_test(test_asset_token_name
    SOURCES test_asset_token_name.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/m2_model_classifier.cpp)

# ── test_settings_apply_on_load ──────────────────────────────
# A graphics setting read from the config file has to reach something.
# Loading only filled the panel's pending fields, so a view distance chosen
# at the login screen was shown on the slider and never applied.
add_executable(test_settings_apply_on_load
    test_settings_apply_on_load.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_schema.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_settings_apply_on_load PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_settings_apply_on_load SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_settings_apply_on_load PRIVATE catch2_main)
# The volumetric light's settings numbering (volumetric_light_math.hpp) is
# glm's company.
wowee_test_link_glm(test_settings_apply_on_load)
add_test(NAME settings_apply_on_load COMMAND test_settings_apply_on_load)
register_test_target(test_settings_apply_on_load)

# ── test_light_coords ────────────────────────────────────────
# Where Light.dbc says a light volume is. The scale was 1.0 against a file
# storing thirty-sixths of a yard on mirrored, swapped, corner-origin axes,
# so no volume matched anywhere and every zone fell back to default light.
wowee_add_test(test_light_coords
    SOURCES test_light_coords.cpp
            ${TEST_COMMON_SOURCES})

# ── test_light_bands ─────────────────────────────────────────
# Which LightParams row and channel a light band belongs to, and where its
# fields are. The block mapping was off by one in both terms and the field
# indices by one, so 12024 of 15300 colour bands read as empty.
add_executable(test_light_bands
    test_light_bands.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_light_bands PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_light_bands SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_light_bands PRIVATE catch2_main)
wowee_test_link_glm(test_light_bands)
add_test(NAME light_bands COMMAND test_light_bands)
register_test_target(test_light_bands)

# ── test_m2_view_distance ────────────────────────────────────
# How far one M2 instance draws. Three separate widenings - a size factor,
# an animation factor and the game object floor - each pushed past the view
# distance the player asked for, so trees and mailboxes hung in the air
# beyond where the terrain and the WMOs stop.
add_executable(test_m2_view_distance
    test_m2_view_distance.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_m2_view_distance PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_view_distance SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_view_distance PRIVATE catch2_main)
wowee_test_link_glm(test_m2_view_distance)
add_test(NAME m2_view_distance COMMAND test_m2_view_distance)
register_test_target(test_m2_view_distance)

# ── test_day_night ───────────────────────────────────────────
# The client's DayNight curves and light blending (3.3.5a): where the
# light, the sun and the moon are at each hour, how far one Light.dbc volume
# reaches, which order the volumes are applied in, the storm blend and the fog
# range.
wowee_add_test(test_day_night
    SOURCES test_day_night.cpp)

# ── test_sky_client ──────────────────────────────────────────
# The rest of the client's sky (3.3.5a): the sun and moons' sizes and
# the Blue Child's clock, the glare, the cloud dome and its cover, WMO
# interior fog and its liquid flags, the HighlightSky glow, the stars' clock,
# which sky models hide the procedural sky, and MFOG / MCSH / MODR / MOHD
# flags as the loaders read them.
wowee_add_test(test_sky_client
    SOURCES test_sky_client.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/wmo_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_wmo_doodad_light ────────────────────────────────────
# How the client lights M2s inside a WMO interior (3.3.5a): a doodad by
# its MODD colour, a unit by the floor's vertex colour, each as an ambient and
# one fixed light with no sun; which doodads an interior group alone owns.
wowee_add_test(test_wmo_doodad_light
    SOURCES test_wmo_doodad_light.cpp)

# ── test_game_clock ──────────────────────────────────────────
# The time of day running on from the server's time and speed. It was stored
# at login and never advanced, so the sky stayed at the login hour.
wowee_add_test(test_game_clock
    SOURCES test_game_clock.cpp)

# ── test_m2_texture_combiner ─────────────────────────────────
# A batch's shader id and the texture stages it selects: which pairs the client
# has, and where each coordinate comes from.
wowee_add_test(test_m2_texture_combiner
    SOURCES test_m2_texture_combiner.cpp)

# -- test_m2_section_visibility -- Which skin sections a unit model shows with
# no geoset filter: every one of a creature model, all but cloak / eye glow of a
# model the character component dresses (T652, the Wretched Thug's back).
wowee_add_test(test_m2_section_visibility
    SOURCES test_m2_section_visibility.cpp)

# -- test_camera_inside_building --
# The camera keeps the terrain unless its unit stands on a building's floor
# (T659, the Culling of Stratholme's town-wide collision model).
wowee_add_test(test_camera_inside_building
    SOURCES test_camera_inside_building.cpp)

# ── test_m2_blend_mode ───────────────────────────────────────
# Whether an M2 batch is alpha tested. Additive batches were forced onto
# the cutout pipeline when their texture had no alpha, which drew every
# glow card as a flat opaque disc.
add_executable(test_m2_blend_mode
    test_m2_blend_mode.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_m2_blend_mode PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_blend_mode SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_blend_mode PRIVATE catch2_main)
add_test(NAME m2_blend_mode COMMAND test_m2_blend_mode)
register_test_target(test_m2_blend_mode)

# ── test_m2_color_track ──────────────────────────────────────
# Where an M2 colour track's first key is. WotLK nests an array per
# sequence; vanilla points straight at the values. Reading one as the other
# gives a plausible colour rather than a failure.
add_executable(test_m2_color_track
    test_m2_color_track.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_m2_color_track PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_m2_color_track SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_m2_color_track PRIVATE catch2_main)
add_test(NAME m2_color_track COMMAND test_m2_color_track)
register_test_target(test_m2_color_track)

# ── test_m2_sequence_blend ───────────────────────────────────
# Blending out of the sequence a model leaves and the client do: smoothstep
# weight over the new sequence's blendTime, the old sequence running on, and
# each track mixed toward its old pose.
wowee_add_test(test_m2_sequence_blend
    SOURCES test_m2_sequence_blend.cpp)

# ── test_m2_locomotion_rate ──────────────────────────────────
# The rate a movement animation plays at, as the client sets it: the unit's
# speed over the sequence's (scaled) movingSpeed, for the ids the client names;
# the stride carried from one moving sequence to the next; and the blended-out
# sequence keeping its rate.
wowee_add_test(test_m2_locomotion_rate
    SOURCES test_m2_locomotion_rate.cpp)

# ── test_m2_sequence_variation ───────────────────────────────
# Which variation of an animation plays, rolled along the chain by frequency as
# the client does, and which loop and transitions each stand state plays.
wowee_add_test(test_m2_sequence_variation
    SOURCES test_m2_sequence_variation.cpp)

# ── test_m2_event_sounds ─────────────────────────────────────
# Which of a model's events its animation passes, and what the game object and
# spell effect callbacks play.
wowee_add_test(test_m2_event_sounds
    SOURCES test_m2_event_sounds.cpp)

# ── test_m2_external_sequences ───────────────────────────────
# Which sequences keep their keyframes in an .anim file, and which of them a
# filtered load asks for. m2_loader knows nothing about the asset tree.
wowee_add_test(test_m2_external_sequences
    SOURCES test_m2_external_sequences.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_dbc_layout_columns ──────────────────────────────────
# Every column a layout names has to exist in the file it describes. A DBC
# asked for a field past the end answers zero for every row, forever, which
# is how the light bands read as empty for as long as they did.
add_executable(test_dbc_layout_columns
    test_dbc_layout_columns.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_dbc_layout_columns PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_dbc_layout_columns SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_dbc_layout_columns PRIVATE catch2_main)
add_test(NAME dbc_layout_columns COMMAND test_dbc_layout_columns)
register_test_target(test_dbc_layout_columns)

# ── test_update_field_indices ────────────────────────────────
# Update field slot numbers against AzerothCore's UpdateFields.h. Reading
# the wrong slot returns a neighbouring field, usually zero for a guid, so
# the feature looks unsent rather than misread.
add_executable(test_update_field_indices
    test_update_field_indices.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_update_field_indices PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_update_field_indices SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_update_field_indices PRIVATE catch2_main)
add_test(NAME update_field_indices COMMAND test_update_field_indices)
register_test_target(test_update_field_indices)

# ── test_opcode_tables ───────────────────────────────────────
# Opcode numbers and the structure around them. All 1306 WotLK numbers were
# checked against AzerothCore's Opcodes.h and agreed; this holds them there
# and pins the _extends inheritance the smaller tables rely on.
add_executable(test_opcode_tables
    test_opcode_tables.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_opcode_tables PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_opcode_tables SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_opcode_tables PRIVATE catch2_main)
add_test(NAME opcode_tables COMMAND test_opcode_tables)
register_test_target(test_opcode_tables)

# ── test_movement_flag_bits ──────────────────────────────────
# Movement flag bits against AzerothCore's UnitDefines.h. FEATHER_FALL and
# WATER_WALK sat on PENDING_STOP and PENDING_STRAFE_STOP, so the client
# asserted a pending stop in every packet while those states were active.
wowee_add_test(test_movement_flag_bits
    SOURCES test_movement_flag_bits.cpp
            ${TEST_COMMON_SOURCES})

# ── test_spell_icon_columns ──────────────────────────────────
# Which columns of SpellIcon.dbc hold the id and the path, against the shipped
# file. Five places carried their own copy of these two numbers, and a wrong
# column answers empty for every row rather than failing.
add_executable(test_spell_icon_columns
    test_spell_icon_columns.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_spell_icon_columns PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_spell_icon_columns SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_spell_icon_columns PRIVATE catch2_main)
wowee_test_link_glm(test_spell_icon_columns)
add_test(NAME spell_icon_columns COMMAND test_spell_icon_columns)
register_test_target(test_spell_icon_columns)

# ── test_json_table_scan ─────────────────────────────────────
# The scanner both expansion table loaders now share. The value parser is the
# point: stoul on "0x12" in base ten answers 0 without raising, and 0 is a
# real opcode and a real update field index.
wowee_add_test(test_json_table_scan
    SOURCES test_json_table_scan.cpp
            ${TEST_COMMON_SOURCES})

# ── test_auction_slot_filter ─────────────────────────────────
# The auction house's filter tree: classes, ItemSubClass.dbc rows in record
# order and the fourteen-row slot tier, read back by QueryAuctionItems the way
# the client lists them.
wowee_add_test(test_auction_slot_filter
    SOURCES test_auction_slot_filter.cpp
            ${TEST_COMMON_SOURCES})

# ── test_player_model_path ───────────────────────────────────
# Which body a character wears. Gender alone does not answer it: a nonbinary
# character picks one, and the preview, the world spawn and the skin textures
# each read that choice differently.
wowee_add_test(test_player_model_path
    SOURCES test_player_model_path.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/character.cpp)

# ── test_equipment_hash ──────────────────────────────────────
# The fingerprint a cache redraws on when the outfit changes. Two copies
# existed, each deciding for itself which fields change how an item looks.
wowee_add_test(test_equipment_hash
    SOURCES test_equipment_hash.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/character.cpp)

# ── test_quest_giver_status ──────────────────────────────────
# DIALOG_STATUS_* and the mark it draws. Five of the eleven values had no name,
# and a value with no name drew nothing at all.
wowee_add_test(test_quest_giver_status
    SOURCES test_quest_giver_status.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_geometry ──────────────────────────────────
# The ray, box and focus tests every collision query is built from. Both
# renderers had their own copy, and a difference moves where the world is solid.
wowee_add_test(test_collision_geometry
    SOURCES test_collision_geometry.cpp
            ${TEST_COMMON_SOURCES})

# ── test_depth_convention ────────────────────────────────────
# The scene's reversed depth and the camera's near-plane sweep (the client's 0.2
# near clip, its camera sweep).
wowee_add_test(test_depth_convention
    SOURCES test_depth_convention.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/camera.cpp)
if(TARGET Vulkan::Vulkan)
    target_link_libraries(test_depth_convention PRIVATE Vulkan::Vulkan)
endif()

# ── test_race_gender_suffix ──────────────────────────────────
# The two-letter race code per-race models are suffixed with. Written out twice
# - the helmet resolver and the shoulder attachment - and a wrong suffix reads
# as "no per-race cut" rather than as an error.
wowee_add_test(test_race_gender_suffix
    SOURCES test_race_gender_suffix.cpp
            ${TEST_COMMON_SOURCES})

# ── test_sample_pick ─────────────────────────────────────────
# Which of a sound bank's samples to play. Three banks wrote out the same
# loop, and its one rule - choose among the loaded ones - is a one-character
# difference from silence.
wowee_add_test(test_sample_pick
    SOURCES test_sample_pick.cpp
            ${TEST_COMMON_SOURCES})

# ── test_footstep_paths ──────────────────────────────────────
# The names the footstep sounds are stored under. Six families, none derivable
# from another, and a name that stops matching the archive is silent.
wowee_add_test(test_footstep_paths
    SOURCES test_footstep_paths.cpp
            ${TEST_COMMON_SOURCES})

# ── test_sun_direction ───────────────────────────────────────
# The sky mirrored a sun below the horizon back up into it, and the lens flare
# is the only thing that asks where the sun is - so the mirror invented one for
# it to draw around at night.
wowee_add_test(test_sun_direction
    SOURCES test_sun_direction.cpp
            ${TEST_COMMON_SOURCES})

# ── test_placement_transform ─────────────────────────────────
# The model matrix a doodad or a building placement becomes. Nothing on flat
# ground can tell the six composition orders apart, so this checks four real
# placements that carry pitch or roll against the world-space bounding boxes
# their own MODF records hold.
wowee_add_test(test_placement_transform
    SOURCES test_placement_transform.cpp
            ${TEST_COMMON_SOURCES})

# ── test_wmo_group_path ──────────────────────────────────────
# The names a WMO's group file might carry. Five loaders tried different
# numbers of them, so a building spelled ".WMO" loaded its interior on some
# paths and silently did not on others.
wowee_add_test(test_wmo_group_path
    SOURCES test_wmo_group_path.cpp
            ${TEST_COMMON_SOURCES})

# ── test_adt_tile_name ───────────────────────────────────────
# The map and tile an ADT's path names. A map whose name holds "_"
# (Azjol_LowerCity, Transport_*) had its first tile read as [32,49] (T332).
wowee_add_test(test_adt_tile_name
    SOURCES test_adt_tile_name.cpp
            ${TEST_COMMON_SOURCES})

# ── test_env_flag ────────────────────────────────────────────
# Reading a boolean out of an environment variable. Five files had their own
# copy and two rules: one read "off" as enabled because it tested only the
# first character.
wowee_add_test(test_env_flag
    SOURCES test_env_flag.cpp
            ${TEST_COMMON_SOURCES})

# ── test_inventory_change ────────────────────────────────────
# Which bags a change of the inventory is told of: the one the item is in.
wowee_add_test(test_inventory_change
    SOURCES test_inventory_change.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/inventory.cpp)

# ── test_inventory_count ─────────────────────────────────────
# How many of an item the bags hold. Counted in five places with two rules:
# the Lua bindings read an occupied slot with a zero stack as one item and the
# client's own counters read it as none, so a reagent could be in the bags and
# absent from the crafting check at the same time.
wowee_add_test(test_inventory_count
    SOURCES test_inventory_count.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/game/inventory.cpp)

# ── test_gather_spells ───────────────────────────────────────
# The mining and herbalism rank ids, which were written out four times across
# two files. A list that gains a rank in one copy and not the others leaves the
# player unable to gather with that rank, silently.
wowee_add_test(test_gather_spells
    SOURCES test_gather_spells.cpp
            ${TEST_COMMON_SOURCES})

# ── test_lfg_update ──────────────────────────────────────────
# The dungeon finder's queue updates and proposals, decided as the client does:
# LFG_PROPOSAL_SUCCEEDED / _FAILED from the update that ends a proposal.
wowee_add_packet_test(test_lfg_update
    SOURCES ${CMAKE_SOURCE_DIR}/src/game/lfg_update.cpp)

# ── test_account_data_times ──────────────────────────────────
# SMSG_ACCOUNT_DATA_TIMES, against the fixed layout the client reads.
wowee_add_packet_test(test_account_data_times)

# ── test_group_list_parse ────────────────────────────────────
# SMSG_GROUP_LIST built as the server writes it and read back, in both its
# shapes. The dungeon finder shape was read a byte long - a seventh field that
# is never sent - so every member of every finder group came out shifted and
# the member count was three bytes of the real count plus a letter of a name.
wowee_add_packet_test(test_group_list_parse)

# ── test_party_wire_codes ────────────────────────────────────
# Party operation and result codes against AzerothCore. PARTY_OP_SWAP is 4
# and SWAP was declared 3, which is not an operation at all, so the field
# could never be recognised as a swap.
wowee_add_test(test_party_wire_codes
    SOURCES test_party_wire_codes.cpp
            ${TEST_COMMON_SOURCES})

# ── test_party_slots ─────────────────────────────────────────
# Who "party1".."party4" and GetPartyMember name. GetPartyMember answered false
# for every slot, and the party frames show on that answer alone.
wowee_add_test(test_party_slots
    SOURCES test_party_slots.cpp
            ${TEST_COMMON_SOURCES})

# ── test_stationery ──────────────────────────────────────────
# The letterhead a letter is written on. Answering nil for it drew the mail
# body's dark brown font on an empty black frame.
wowee_add_test(test_stationery
    SOURCES test_stationery.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_facets ────────────────────────────────────
# The faces the movement sweep is given: which way each source's normals
# point, which faces each source leaves out, and the client's box test.
wowee_add_test(test_collision_facets
    SOURCES test_collision_facets.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_sweep ─────────────────────────────────────
# The client's body sweep: the box-on-a-pyramid body, the clip and the solve
# it is built from, and what it answers against floors, walls and slopes.
wowee_add_test(test_collision_sweep
    SOURCES test_collision_sweep.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_sweep.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_fit ───────────────────────────────────────
# Whether a grown unit still fits where it stands: the grown body's size, and
# the body and box overlap tests against world faces.
wowee_add_test(test_collision_fit
    SOURCES test_collision_fit.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_sweep.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_hover ─────────────────────────────────────
# Hovering: held the hover height over the ground, made up at 3.5 yards a
# second, a fall where the ground drops away, a slide along a wall.
wowee_add_test(test_collision_hover
    SOURCES test_collision_hover.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_sweep.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_walk.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_fall.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_hover.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_swim ──────────────────────────────────────
# Swimming and flying: when a unit swims, the surface holding a swimmer
# under it, the jump out, and the plain sweep a flyer makes.
wowee_add_test(test_collision_swim
    SOURCES test_collision_swim.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_sweep.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_walk.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_fall.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_swim.cpp
            ${TEST_COMMON_SOURCES})

# ── test_swim_motion ─────────────────────────────────────────
# How a swimmer and a flyer move by their keys: along the pitch, up and down at
# the speed itself, no buoyancy. Header-only.
wowee_add_test(test_swim_motion
    SOURCES test_swim_motion.cpp
            ${TEST_COMMON_SOURCES})

# ── test_cast_times ──────────────────────────────────────────
# UnitCastingInfo's start and end, fixed for a cast (T405). Header-only.
wowee_add_test(test_cast_times
    SOURCES test_cast_times.cpp
            ${TEST_COMMON_SOURCES})

# ── test_mount_special ───────────────────────────────────────
# What the jump key does on a mount: one that stands rears. Header-only.
wowee_add_test(test_mount_special
    SOURCES test_mount_special.cpp
            ${TEST_COMMON_SOURCES})

# ── test_auto_attack ─────────────────────────────────────────
# The player's own attack: asked for at any distance, said too far by the
# server alone. Header-only.
wowee_add_test(test_auto_attack
    SOURCES test_auto_attack.cpp
            ${TEST_COMMON_SOURCES})

# ── test_binding_lookup ──────────────────────────────────────
# Which binding a press runs, and the client's default ones. Header-only.
wowee_add_test(test_binding_lookup
    SOURCES test_binding_lookup.cpp
            ${TEST_COMMON_SOURCES})

# ── test_mover_report ────────────────────────────────────────
# What the movement state is told of a step: a fall ended on ground however it
# came there, a swim its flags do not say. Header-only.
wowee_add_test(test_mover_report
    SOURCES test_mover_report.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_fall ──────────────────────────────────────
# The client's fall: its curve and the time read back off it, landing, a
# jump's arc, a ceiling, a wall slid down, a walk off an edge.
wowee_add_test(test_collision_fall
    SOURCES test_collision_fall.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_sweep.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_walk.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_fall.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_walk ──────────────────────────────────────
# The client's ground movement on the sweep: level ground, walls met head on
# and at an angle, steps under and over the step height, an edge, slopes
# either side of 50 degrees going up and down.
wowee_add_test(test_collision_walk
    SOURCES test_collision_walk.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_sweep.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_walk.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/collision_fall.cpp
            ${TEST_COMMON_SOURCES})

# ── test_collision_liquid ────────────────────────────────────
# The liquid level a swimmer's depth is read from: a building group's by
# its tiles, and the two tests on a chunk's.
wowee_add_test(test_collision_liquid
    SOURCES test_collision_liquid.cpp
            ${TEST_COMMON_SOURCES})

# ── test_liquid_place ────────────────────────────────────────
# Which liquid a point is in, by the place it is in: a room under a lake is
# dry. Reads the sources for what still asks by x and y alone.
wowee_add_test(test_liquid_place
    SOURCES test_liquid_place.cpp
            ${TEST_COMMON_SOURCES})

# ── test_wmo_liquid_load ──
# A placed building's liquids, whoever placed it: a map that is one
# building (Molten Core) gets its groups' liquids as a tile's building does.
wowee_add_test(test_wmo_liquid_load
    SOURCES test_wmo_liquid_load.cpp
            ${TEST_COMMON_SOURCES})

# ── test_rt_light_reach ──
# How far the traced point lights are shown: a share of the view distance,
# at most the 120 yards they always had, fading out before the cut.
wowee_add_test(test_rt_light_reach
    SOURCES test_rt_light_reach.cpp
            ${TEST_COMMON_SOURCES})

# ── test_m2_billboard ──
# M2 billboard bones: the cylindrical ones turn about their own axis.
wowee_add_test(test_m2_billboard
    SOURCES test_m2_billboard.cpp
            ${TEST_COMMON_SOURCES})

# ── test_stream_times ────────────────────────────────────────
# The length shown of a stream is not asked of the decoder the audio thread
# reads. The audio library without a device.
wowee_add_test(test_stream_times
    SOURCES test_stream_times.cpp
            ${TEST_COMMON_SOURCES})

# ── test_polygon_triangulate ─────────────────────────────────
# Ear clipping for quest blob outlines, which are regularly concave. The
# check is that the triangles cover the ring's own area and no more.
wowee_add_test(test_polygon_triangulate
    SOURCES test_polygon_triangulate.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/polygon_triangulate.cpp
            ${TEST_COMMON_SOURCES})

# ── test_raid_mark_names ─────────────────────────────────────
# The eight raid marker names, which /mark matches lowercase and the minimap
# prints capitalised. They were written out three times; the words the
# command accepts are now derived, so they are pinned here.
wowee_add_test(test_raid_mark_names
    SOURCES test_raid_mark_names.cpp
            ${TEST_COMMON_SOURCES})

# ── test_spell_mod_ops ───────────────────────────────────────
# Spell modifier op numbers against AzerothCore's SpellDefines.h. Ops 0-19
# were right; from 20 the list was the Cataclysm one on a 3.3.5 head, so op
# 22 was named for dispel resistance where the server means a periodic.
wowee_add_test(test_spell_mod_ops
    SOURCES test_spell_mod_ops.cpp
            ${TEST_COMMON_SOURCES})

# ── test_adt_truncation ──────────────────────────────────────
# What the ADT parser does with a file that lies about its own sizes. The
# chunk readers took a bare pointer and a length as separate arguments and
# trusted every caller's arithmetic; one of those sums wrapped, turning a
# four-byte MCAL into a memcpy length of 1.8e19. Malformed input only -- run
# under --asan, where an overrun fails rather than passing unnoticed.
wowee_add_test(test_adt_truncation
    SOURCES test_adt_truncation.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_adt_mclq ────────────────────────────────────────────
# Which MCLQ liquid tiles the loader keeps: every one but the 0x0F nibble's.
# The deep-water bit 0x80 once read as "hidden" and cut the open sea off.
wowee_add_test(test_adt_mclq
    SOURCES test_adt_mclq.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_blp_truncation ──────────────────────────────────────
# What the BLP loader does with a texture that lies about its own sizes. The
# decompressors derived how much source to read from width and height and
# bounded only the destination, so a 4096x4096 DXT1 header with an eight-byte
# mip level read two megabytes out of an eight-byte buffer. Malformed input
# only -- run under --asan, where the overrun fails rather than passing.
wowee_add_test(test_blp_truncation
    SOURCES test_blp_truncation.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp)

# ── test_grass_blade_layout ────────────────────────────
# The C++ and GLSL views of a grass blade have to agree byte for byte, and a
# disagreement is silent: it compiles, passes validation, and renders the wrong
# thing. Header-only on purpose -- grass_blade.hpp needs nothing but glm, so
# this stays a fast test rather than one that drags in a Vulkan context.
wowee_add_test(test_grass_blade_layout
    SOURCES test_grass_blade_layout.cpp)

# ── test_adt_alpha ─────────────────────────────────────
# MCAL alpha maps, and the row and column at the end of a four-bit one that are
# not data. Left alone they put a hard line between every pair of chunks.
wowee_add_test(test_adt_alpha
    SOURCES test_adt_alpha.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_grass_terrain ─────────────────────────────────
# Whether grass grows at a point, answered from the ADT's own ground-effect
# ids rather than from a classifier of ours. Headless: the chunks are built by
# hand, so this needs no device, no tile and no world.
wowee_add_test(test_grass_terrain
    SOURCES test_grass_terrain.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_terrain.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_profile.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/terrain_mesh.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_grass_population ──────────────────────────────
# Blades generated from terrain suitability. Most of these cases are one
# property from different angles: a blade's identity comes from its world
# lattice cell and nothing else, so rebuilding the population as the player
# moves cannot shuffle the field.
wowee_add_test(test_grass_population
    SOURCES test_grass_population.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_population.cpp)

# ── test_grass_profile ─────────────────────────────────
# What grass looks like on a patch of ground, from the detail doodads the map
# places there. The asset names carry the classification, so nothing here knows
# what a zone is - a profile needing a per-zone correction would be the wrong
# shape entirely.
wowee_add_test(test_grass_profile
    SOURCES test_grass_profile.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_profile.cpp)

# ── test_grass_biomes ──────────────────────────────────
# The per-zone look table: parsing, subzone-over-zone matching, and that an
# override multiplies the scales and replaces the colours it names while
# leaving everything else the effect data derived.
wowee_add_test(test_grass_biomes
    SOURCES test_grass_biomes.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_biomes.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_profile.cpp)

# ── test_grass_clearing ────────────────────────────────
# The clearings the placed world presses into the grass: box distance, the
# cleared ring, the ease band, and the minimum across overlapping sources.
wowee_add_test(test_grass_clearing
    SOURCES test_grass_clearing.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/grass_clearing.cpp)

# ── test_grass_cull_math ───────────────────────────────
# The frustum arithmetic the grass cull performs, run for a camera turned all
# the way round. Grass vanishing in one world direction is a claim about this
# and nothing else, and it is cheaper to measure than to reason about.
wowee_add_test(test_grass_cull_math
    SOURCES test_grass_cull_math.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/frustum.cpp)

# ── test_pass_ablation ───────────────────────────────
# The phase walk and the arithmetic of the ablation report. It is the only
# instrument that can attribute a frame on a driver that resolves every
# in-pass GPU timestamp to the same clock, so there is nothing else to check
# its numbers against.
wowee_add_test(test_pass_ablation
    SOURCES test_pass_ablation.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/pass_ablation.cpp)

# ── test_spell_missile ───────────────────────────────
# The arithmetic of the client's spell missile: which attachment it aims at,
# which targets get one, how far it moves a frame, that it homes and that it
# faces where it goes. Header-only, so no renderer.
wowee_add_test(test_spell_missile
    SOURCES test_spell_missile.cpp)

# ── test_original_interface ──────────────────────────
# The interface departures the user took back (T339).
wowee_add_test(test_original_interface SOURCES test_original_interface.cpp)

# ── test_built_beside ────────────────────────────────
# What a frame takes from a thread of its own once it is there, and the
# character selection's view made so.
wowee_add_test(test_built_beside SOURCES test_built_beside.cpp)
target_link_libraries(test_built_beside PRIVATE Threads::Threads)

# ── test_char_sections ───────────────────────────────
# CharSections' head layers - face, facial hair, scalp - in the client's order.
wowee_add_test(test_char_sections
    SOURCES test_char_sections.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/char_sections.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_layout.cpp)

# ── test_spell_kit ───────────────────────────────────
# A spell visual kit on a unit: its models' attachments, a model-attach row's
# offset and turn, when an aura's Flags 8 state kit shows, and the camera shakes
# a kit starts.
wowee_add_test(test_spell_kit
    SOURCES test_spell_kit.cpp)

# ── test_dynamic_object_visual ───────────────────────
# A dynamic object's model: its effect, its scale and its sequences.
wowee_add_test(test_dynamic_object_visual
    SOURCES test_dynamic_object_visual.cpp)

# ── test_spell_missiles_in_flight ────────────────────
# The casts whose missile still flies, which hold a dynamic object hidden.
wowee_add_test(test_spell_missiles_in_flight
    SOURCES test_spell_missiles_in_flight.cpp)

# ── test_blizzard_object ─────────────────────────────
# A kit's CharProc 9: the models it drops over a dynamic object's area.
wowee_add_test(test_blizzard_object
    SOURCES test_blizzard_object.cpp)

# ── test_spell_visual_choice ─────────────────────────
# Which of a spell's SpellVisuals shows, by violenceLevel.
wowee_add_test(test_spell_visual_choice
    SOURCES test_spell_visual_choice.cpp)

# ── test_spell_chain ─────────────────────────────────
# SpellChainEffects beams: the row, a chain's bolts and the lightning strip.
wowee_add_test(test_spell_chain
    SOURCES test_spell_chain.cpp)

# ── test_vehicle_seat ────────────────────────────────
# Vehicles and passengers: the roster, a seat's row, the passenger's matrix and
# ride animation.
wowee_add_test(test_vehicle_seat
    SOURCES test_vehicle_seat.cpp ${CMAKE_SOURCE_DIR}/src/game/vehicle.cpp)

# ── test_vehicle_transition ─────────────────────────
# A passenger's way into and out of its seat.
wowee_add_test(test_vehicle_transition
    SOURCES test_vehicle_transition.cpp ${CMAKE_SOURCE_DIR}/src/game/vehicle.cpp)

# ── test_vehicle_ui ──────────────────────────────────
# What VehicleMenuBar reads: the seats a vehicle shows, the vehicle they count
# from, the seat map.
wowee_add_test(test_vehicle_ui
    SOURCES test_vehicle_ui.cpp ${CMAKE_SOURCE_DIR}/src/game/vehicle.cpp)

# ── test_cast_interrupt ──────────────────────────────
# Whether a cast shows as not interruptible.
wowee_add_test(test_cast_interrupt
    SOURCES test_cast_interrupt.cpp)

# ── test_vehicle_mover ───────────────────────────────
# The active mover's switches and the pitch over time (vehicle_mover.hpp).
wowee_add_test(test_vehicle_mover
    SOURCES test_vehicle_mover.cpp)

# ── test_possess_camera ──────────────────────────────
# A possessed unit moves without its master, the camera's pivot on the model it
# follows, the spellbook's tabs.
wowee_add_test(test_possess_camera
    SOURCES test_possess_camera.cpp)

# ── test_camera_mount ────────────────────────────────
# The camera's height on a mount and in water, its eases, the pivot's line up
# and the pull-in after a hit, the model's fade curve.
wowee_add_test(test_camera_mount
    SOURCES test_camera_mount.cpp)

# ── test_vehicle_packets ─────────────────────────────
# The seat requests and the eject.
wowee_add_packet_test(test_vehicle_packets)

# ── test_update_vehicle_block ────────────────────────
# The movement block's seat byte and UPDATEFLAG_VEHICLE's row.
wowee_add_packet_test(test_update_vehicle_block)

# ── test_mount_transition ────────────────────────────
# CharProc 16's mount transition.
wowee_add_test(test_mount_transition
    SOURCES test_mount_transition.cpp)

# ── test_mount_seat ──────────────────────────────────
# A unit on its mount: its size and its rider's pose.
wowee_add_test(test_mount_seat
    SOURCES test_mount_seat.cpp)

# ── test_mount_bank ──────────────────────────────────
# A flying mount banks into the turn, a ground mount never.
wowee_add_test(test_mount_bank
    SOURCES test_mount_bank.cpp ../src/rendering/animation/mount_motion.cpp)

# ── test_chat_spam_filter ────────────────────
# The server's spam regexes mask matched runs in player chat, skipping colour
# spans.
wowee_add_test(test_chat_spam_filter
    SOURCES test_chat_spam_filter.cpp ${CMAKE_SOURCE_DIR}/src/game/chat_spam_filter.cpp
            ${TEST_COMMON_SOURCES})

# ── test_rider_mount_wait ────────────────────────────
# A rider kept out of the world until its mount is drawn.
wowee_add_test(test_rider_mount_wait
    SOURCES test_rider_mount_wait.cpp)

# ── test_player_dress_wait ───────────────────────────
# Another player held back until its first dress is on (T661).
wowee_add_test(test_player_dress_wait
    SOURCES test_player_dress_wait.cpp)

# ── test_loading_screen_layout ───────────────────────
# The world loading screen's picture and bar.
wowee_add_test(test_loading_screen_layout
    SOURCES test_loading_screen_layout.cpp)

# ── test_glue_scene ──────────────────────────────────
# The glue screens' background scene.
wowee_add_test(test_glue_scene
    SOURCES test_glue_scene.cpp)

# ── test_spell_chain_targets_packet ──────────────────
# SMSG_SPELL_UPDATE_CHAIN_TARGETS as the client reads it.
wowee_add_packet_test(test_spell_chain_targets_packet)

# ── test_swing_trail ─────────────────────────────────
# A weapon's swing trail, which a kit's CharProc 8 starts.
wowee_add_test(test_swing_trail
    SOURCES test_swing_trail.cpp)

# ── test_spell_go_targets ────────────────────────────
# SMSG_SPELL_GO's target flags and points, which a ground missile flies to.
wowee_add_packet_test(test_spell_go_targets)

# ── test_wire_positions ──────────────────────────────
# Places on the wire - gossip points, minimap pings, battleground positions,
# a GM ticket's, a passenger's offset - in the coordinates each side takes.
wowee_add_packet_test(test_wire_positions)

# ── test_transport_facing ────────────────────────────
# A passenger's facing on a transport: kept on it as the wire has it, the
# transport's own added in the world.
wowee_add_packet_test(test_transport_facing)

# ── test_game_object_rotation ──────────────────────
# A game object's packed rotation: read, unpacked, faced and drawn by.
wowee_add_packet_test(test_game_object_rotation)

# ── test_transport_rotation ────────────────────────
# An elevator's or a tram's turn along its path, TransportRotation.dbc.
wowee_add_test(test_transport_rotation
    SOURCES test_transport_rotation.cpp)

# ── test_transport_boarding ────────────────────────
# Which transport the player is on, from the ground under its feet.
wowee_add_test(test_transport_boarding
    SOURCES test_transport_boarding.cpp)
# ── test_game_replay ─────────────────────────────────────────
# Server packets through GameHandler's own dispatch, against the real WotLK
# tables. GameHandler reaches into nearly every part of the client, so this
# links the client's own objects, minus its main, rather than a source list:
# nothing is compiled twice, and nothing here can drift from what the client
# is built from. The properties are read when the build is generated, so
# libraries the root file adds to the client after this directory are seen.
# The filter drops main by the object names Makefiles, Ninja, Xcode and Visual
# Studio give it; src/main.cpp is the only file of that name in the client.
if(NOT ANDROID)
    add_executable(test_game_replay test_game_replay.cpp
        "$<FILTER:$<TARGET_OBJECTS:wowee>,EXCLUDE,/main([.]cpp)?[.]o(bj)?$>")
    target_include_directories(test_game_replay PRIVATE ${TEST_INCLUDE_DIRS}
        $<TARGET_PROPERTY:wowee,INCLUDE_DIRECTORIES>)
    target_include_directories(test_game_replay SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
    target_compile_definitions(test_game_replay PRIVATE
        $<TARGET_PROPERTY:wowee,COMPILE_DEFINITIONS>)
    target_link_libraries(test_game_replay PRIVATE catch2_main
        $<TARGET_PROPERTY:wowee,LINK_LIBRARIES>)
    wowee_test_link_glm(test_game_replay)
    target_link_directories(test_game_replay PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_DIRECTORIES>)
    target_sources(test_game_replay PRIVATE test_game_replay_item_push.cpp)
    target_link_options(test_game_replay PRIVATE
        $<TARGET_PROPERTY:wowee,LINK_OPTIONS>)
    target_sources(test_game_replay PRIVATE test_game_replay_cast_guids.cpp)
    add_dependencies(test_game_replay wowee)
    add_test(NAME game_replay COMMAND test_game_replay)
    target_sources(test_game_replay PRIVATE test_game_replay_energize.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_playtest.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_quests.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_threat.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_stance_bar.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_taxi.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_spline.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_interface.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_macros.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_owner.cpp)
    target_sources(test_game_replay PRIVATE test_game_replay_pet.cpp)
    # A finger dragging a spell onto an action slot: SDL's touch events through
    # the touch controls, ImGui's mouse and the interface's dispatch.
    target_sources(test_game_replay PRIVATE test_game_replay_touch_drag.cpp)
    register_test_target(test_game_replay)
endif()

# ── Sanitizers, once every test target exists ────────────────
# This must be the last thing in this file. The loop walks ALL_TEST_TARGETS,
# which register_test_target appends to as each test is declared, so the
# equivalent block higher up only ever saw the targets above it -- 47 tests are
# declared after it. `./test.sh --asan` was building those uninstrumented and
# reporting them as passing.
#
# Re-applying to targets the earlier block already covered is harmless: the
# flags are identical and repeat on the command line.
get_property(ALL_TEST_TARGETS GLOBAL PROPERTY WOWEE_ALL_TEST_TARGETS)
list(LENGTH ALL_TEST_TARGETS _wowee_test_target_count)
message(STATUS "Test targets registered: ${_wowee_test_target_count}")

if(WOWEE_ENABLE_ASAN AND NOT MSVC)
    foreach(_t IN LISTS ALL_TEST_TARGETS)
        target_compile_options(${_t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${_t} PRIVATE -fsanitize=address,undefined)
    endforeach()
endif()

# A precompiled header for the test targets was tried here and removed: with
# ~140 executables each generating its own PCH, building them cost as much as
# the re-parsing it saved (950.8 s of CPU against 945.2 s without). The main
# target benefits because it is one target over 413 objects; the tests are the
# opposite shape. Do not re-add it without measuring.

# ── test_detail_doodad_placement ─────────────────────────────
# Where the client puts ground clutter on a chunk.
wowee_add_test(test_detail_doodad_placement
    SOURCES test_detail_doodad_placement.cpp
            ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_alpha.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/adt_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/core/frame_profiler.cpp)

# ── test_weapon_attachment ───────────────────────────────────
# Where the client hangs weapons and shoulders (core/weapon_attachment.hpp).
wowee_add_test(test_weapon_attachment
    SOURCES test_weapon_attachment.cpp)

# ── test_loot_sparkles ──────────────────────────────────────
# A corpse's loot sparkle: on the creature's attachment, at its size.
wowee_add_test(test_loot_sparkles
    SOURCES test_loot_sparkles.cpp)

# ── test_search_fold ────────────────────────────────────────
# The profession and trainer windows' search: case and accents folded by
# the client's language.
wowee_add_test(test_search_fold
    SOURCES test_search_fold.cpp ${CMAKE_SOURCE_DIR}/src/core/search_fold.cpp)

# ── test_wdl_loader ─────────────────────────────────────────
# The .wdl horizon's heights and tiles (pipeline/wdl_loader.hpp).
wowee_add_test(test_wdl_loader
    SOURCES test_wdl_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/wdl_loader.cpp)

# ── test_terrain_stream_set ─────────────────────────────────
# Which terrain tiles are streamed about a place: by position alone, a square
# holding all the far clip reaches (rendering/terrain_stream_set.hpp).
wowee_add_test(test_terrain_stream_set
    SOURCES test_terrain_stream_set.cpp)

# ── test_terrain_mega_slots ─────────────────────────────────
# The terrain mega buffers' fixed slots (rendering/terrain_mega_slots.hpp)
# through a long multi-zone flight: no slot ever reaches two live chunks, none
# is reused while a frame in flight may still read it.
wowee_add_test(test_terrain_mega_slots
    SOURCES test_terrain_mega_slots.cpp)

# ── test_collision_cell_lists ───────────────────────────────
# A building group's collision cells in one array each
# (rendering/collision_cell_lists.hpp): the same triangles in the same order
# per cell, floors and walls merged back into the one list.
wowee_add_test(test_collision_cell_lists
    SOURCES test_collision_cell_lists.cpp)

# ── test_memory_estimate ────────────────────────────────────
# /mem's container estimates (core/memory_estimate.hpp): strings past their
# short buffer, vectors, hash and ordered maps in 16-byte heap blocks.
wowee_add_test(test_memory_estimate
    SOURCES test_memory_estimate.cpp)

# ── test_horizon_coverage ───────────────────────────────────
# The ground's far-clip cube and the .wdl horizon together cover the view out
# to the far clip at any field of view, turn and pitch (pipeline::wdl::tileDraw).
wowee_add_test(test_horizon_coverage
    SOURCES test_horizon_coverage.cpp)

# ── test_fishing_line ────────────────────────────────────────
# The line from a fishing pole to its bobber (rendering/fishing_line_geometry.hpp).
wowee_add_test(test_fishing_line
    SOURCES test_fishing_line.cpp)

# ── test_pvp_flags ───────────────────────────────────────────
# The PvP flags and where each version keeps them (game/pvp_flags.hpp).
wowee_add_test(test_pvp_flags
    SOURCES test_pvp_flags.cpp)

# ── test_character_component ─────────────────────────────────
# How worn items and a guild tabard layer on the body (core/character_component.hpp).
wowee_add_test(test_character_component
    SOURCES test_character_component.cpp)

# ── test_client_periodic_triggers ────────────────────────────
# Aura 48's client timers (game/client_periodic_triggers.hpp).
wowee_add_test(test_client_periodic_triggers
    SOURCES test_client_periodic_triggers.cpp)

# ── test_dialog_emotes ───────────────────────────────────────
# An NPC's dialog emotes played one after another (game/dialog_emotes.hpp).
wowee_add_test(test_dialog_emotes
    SOURCES test_dialog_emotes.cpp)

# ── test_text_emote_line ─────────────────────────────────────
# A text emote's chat line from its EmotesText slots (game/text_emote_line.hpp).
wowee_add_test(test_text_emote_line
    SOURCES test_text_emote_line.cpp)

# ── test_corpse_look ─────────────────────────────────────────
# What a corpse's fields say it looks like (game/corpse_look.hpp).
wowee_add_test(test_corpse_look
    SOURCES test_corpse_look.cpp)

# ── test_client_ribbon ───────────────────────────────────────
# The client's ribbon emitter (rendering/client_ribbon.hpp).
wowee_add_test(test_client_ribbon
    SOURCES test_client_ribbon.cpp)

# ── test_blob_shadow ─────────────────────────────────────────
# The client's blob shadow under a unit (rendering/blob_shadow.hpp).
wowee_add_test(test_blob_shadow
    SOURCES test_blob_shadow.cpp)

# ── test_shadow_pass_work ────────────────────────────────────
# What the shadow pass records with dynamic shadows on and off
# (rendering/shadow_pass_work.hpp).
wowee_add_test(test_shadow_pass_work
    SOURCES test_shadow_pass_work.cpp)

# ── test_mirror_image ────────────────────────────────────────
# SMSG_MIRRORIMAGE_DATA, which dresses a unit drawn as a player character
# (game/mirror_image.hpp).
wowee_add_test(test_mirror_image
    SOURCES test_mirror_image.cpp)

# ── test_interface_prefetch ──────────────────────────────────
# The interface's files read ahead into memory, and found by any spelling.
wowee_add_test(test_interface_prefetch
    SOURCES test_interface_prefetch.cpp ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/addons/interface_prefetch.cpp)

# ── test_world_settle ────────────────────────────────────────
# When the loading screen kept over the world's first frames may go.
wowee_add_test(test_world_settle
    SOURCES test_world_settle.cpp)

# ── test_unit_or_name ────────────────────────────────────────
# InviteUnit/UninviteUnit's unit token or name (addons/unit_or_name.hpp).
wowee_add_test(test_unit_or_name
    SOURCES test_unit_or_name.cpp)

# ── test_gossip_quest_status ─────────────────────────────────
# Which taken quests the gossip and greeting lists show as ready to hand in
# (game/gossip_quest_status.hpp).
wowee_add_test(test_gossip_quest_status
    SOURCES test_gossip_quest_status.cpp)

# ── test_generation_keyed_cache ──────────────────────────────
# What is made over the scene's targets is let go when they are rebuilt,
# whatever handles the new ones get (rendering/generation_keyed_cache.hpp).
wowee_add_test(test_generation_keyed_cache
    SOURCES test_generation_keyed_cache.cpp)

# ── test_quality_summary ─────────────────────────────────────
# The settings line /perf shows (rendering/quality_summary.hpp).
wowee_add_test(test_quality_summary
    SOURCES test_quality_summary.cpp)

# ── test_light_space_cull ────────────────────────────────────
# Whether a box can reach a shadow cascade's tile
# (rendering/light_space_cull.hpp).
wowee_add_test(test_light_space_cull
    SOURCES test_light_space_cull.cpp)

# ── test_selection_circle ────────────────────────────────────
# The circle under the target (rendering/selection_circle.hpp).
wowee_add_test(test_selection_circle
    SOURCES test_selection_circle.cpp)

# ── test_minimap_zoom ────────────────────────────────────────
# The minimap's six zoom levels and their reach (rendering/minimap_zoom.hpp).
wowee_add_test(test_minimap_zoom
    SOURCES test_minimap_zoom.cpp)

# ── test_minimap_blips ───────────────────────────────────────
# The minimap's blips: atlas cells, sizes, reach and rim arrows (rendering/minimap_blips.hpp).
wowee_add_test(test_minimap_blips
    SOURCES test_minimap_blips.cpp)

# ── test_sound_listener ──────────────────────────────────────
# Where the world frame puts the sound listener (audio/sound_listener.hpp).
wowee_add_test(test_sound_listener
    SOURCES test_sound_listener.cpp)
# ── test_world_pick ──────────────────────────────────────────
# What the world frame's ray pick may find (game/world_pick.hpp).
wowee_add_test(test_world_pick
    SOURCES test_world_pick.cpp)

# ── test_unit_model_events ───────────────────────────────────
# What a unit's model events play: fidgets, wings, births, footfalls (rendering/unit_model_events.hpp).
wowee_add_test(test_unit_model_events
    SOURCES test_unit_model_events.cpp)

# ── test_unit_cast_visual ────────────────────────────────────
# The cast a unit shows (+0xa60) and its animating bits (game/unit_cast_visual.hpp).
wowee_add_test(test_unit_cast_visual
    SOURCES test_unit_cast_visual.cpp)

# ── test_melee_sound ─────────────────────────────────────────
# What a melee swing's kept hit plays as its attacker's model lands it.
wowee_add_test(test_melee_sound
    SOURCES test_melee_sound.cpp)

# ── test_cinematic ───────────────────────────────────────────
# A cinematic's camera tracks and its course, fades and all (game/cinematic.hpp,
# rendering/m2_camera_track.hpp).
wowee_add_test(test_cinematic
    SOURCES test_cinematic.cpp
            ${CMAKE_SOURCE_DIR}/src/game/cinematic.cpp)

# ── test_texture_variants ────────────────────────────────────
# Interface art for additive drawing and Texture:SetDesaturated.
wowee_add_test(test_texture_variants
    SOURCES test_texture_variants.cpp)

# ── test_zone_ambience ───────────────────────────────────────
# The ambience's slots, a place's and a world state's ambience, and the
# liquid's sound, as the client picks them.
wowee_add_test(test_zone_ambience
    SOURCES test_zone_ambience.cpp)

# ── test_zone_music ──────────────────────────────────────────
# The music's slots, the silence between tracks, the intros' delay and a
# kit's file, as the client picks them.
wowee_add_test(test_zone_music
    SOURCES test_zone_music.cpp)

# ── test_screen_effect_state ─────────────────────────────────
# The full-screen effects' CPU side: rows, drunk blur, wave, nether field, fog noise.
wowee_add_test(test_screen_effect_state
    SOURCES test_screen_effect_state.cpp)

# ── test_minimap_tracking ────────────────────────────────────
# The tracking menu's own entries: town services, the mailbox, low-level quests.
wowee_add_test(test_minimap_tracking
    SOURCES test_minimap_tracking.cpp)

# ── test_wmo_portal_walk ─────────────────────────────────────
# What a camera in a room sees of the outside (rendering/wmo_portal_walk.hpp).
wowee_add_test(test_wmo_portal_walk
    SOURCES test_wmo_portal_walk.cpp ${CMAKE_SOURCE_DIR}/src/rendering/frustum.cpp)

# ── test_minimap_indoor ──────────────────────────────────────
# The indoor minimap's WMO pictures: tiles, names, area and groups (rendering/minimap_indoor.hpp).
wowee_add_test(test_minimap_indoor
    SOURCES test_minimap_indoor.cpp)

# ── test_portrait_camera ─────────────────────────────────────
# A portrait's framing and still drawing (rendering/portrait_camera.hpp).
wowee_add_test(test_portrait_camera
    SOURCES test_portrait_camera.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/frustum.cpp)

# ── test_quest_marker_facing ─────────────────────────────────
# The questgiver's mark turned to the camera (rendering/quest_giver_markers.hpp).
wowee_add_test(test_quest_marker_facing
    SOURCES test_quest_marker_facing.cpp)

# ── test_unit_name_anchor ────────────────────────────────────
# Where names and plates go, their range and dimming (rendering/unit_name_anchor.hpp).
wowee_add_test(test_unit_name_anchor
    SOURCES test_unit_name_anchor.cpp)

# ── test_close_trace ─────────────────────────────────────────
# The world socket's trace when the server closes it (network/close_trace.hpp).
wowee_add_test(test_close_trace
    SOURCES test_close_trace.cpp)

# ── test_client_weather ──────────────────────────────────────
# The client's rain, snow and sand (rendering/client_weather.hpp):
# density, rates, spawns, the ground cache and the lean with the player's movement.
wowee_add_test(test_client_weather
    SOURCES test_client_weather.cpp)

# ── test_rt_capability ───────────────────────────────────────
# Whether the device can run the ray traced lighting, and what it lacks when it
# cannot (rendering/rt_capability.hpp): the tracer, the deferred passes, MSAA.
wowee_add_test(test_rt_capability
    SOURCES test_rt_capability.cpp)

# ── test_player_display_flags ────────────────────────────────
# PLAYER_FLAGS' hide-helm and hide-cloak bits on any player's model.
wowee_add_test(test_player_display_flags
    SOURCES test_player_display_flags.cpp)

# ── test_unit_name_rules ─────────────────────────────────────
# Which units are named and plated, and the name cvars' defaults (game/unit_name_rules.hpp).
wowee_add_test(test_unit_name_rules
    SOURCES test_unit_name_rules.cpp)

# ── test_ground_target ───────────────────────────────────────
# Casting at a place on the ground: packet, radius, range (game/ground_target.hpp).
wowee_add_packet_test(test_ground_target)

# ── test_zone_area ───────────────────────────────────────────
# Where the player is, as the client names it: the area under the feet (a
# building's before the ground's), the zone and subzone, the texts and the
# zone events (game/zone_area.hpp).
wowee_add_test(test_zone_area
    SOURCES test_zone_area.cpp)

# ── test_m2_particle_motion ──────────────────────────────────
# A particle's step (drag, wind, gravity) and the spline emitter's curve
# (rendering/m2_particle_motion.hpp).
wowee_add_test(test_m2_particle_motion
    SOURCES test_m2_particle_motion.cpp)

# ── test_player_facing ───────────────────────────────────────
# GetPlayerFacing answers the server orientation, not the canonical yaw.
wowee_add_test(test_player_facing
    SOURCES test_player_facing.cpp)

# ── test_doodad_model_plan ───────────────────────────────────
# A tile's WMO doodad models parsed in parallel on the terrain workers: each
# model once, the first doodad to use it carrying it, results in doodad order.
wowee_add_test(test_doodad_model_plan
    SOURCES test_doodad_model_plan.cpp)

# ── test_m2_drawable_content ─────────────────────────────────
# Emitter-only models (smoke, steam, bubbles; a creature's gas cloud, a
# weapon's glow) are kept, not dropped as meshless. Reads the sources for what
# draws a unit and its items.
wowee_add_test(test_m2_drawable_content
    SOURCES test_m2_drawable_content.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_asset_loader.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/m2_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_binding_command ─────────────────────────────────────
# The SPELL, ITEM, MACRO and CLICK binding commands the key dispatch carries out
# itself, as SetBindingSpell and its siblings write them.
wowee_add_test(test_binding_command
    SOURCES test_binding_command.cpp)

# ── test_account_bindings ────────────────────────────────────
# The key bindings the realm keeps (bindings-cache.wtf): read over the defaults,
# written as the keys moved off them.
wowee_add_test(test_account_bindings
    SOURCES test_account_bindings.cpp)

# ── test_client_cvar_registry ────────────────────────────────
# The client's own CVars and their registration flags, which GetCVarInfo and
# GetCVarAbsoluteMin/Max answer from.
wowee_add_test(test_client_cvar_registry
    SOURCES test_client_cvar_registry.cpp ${CMAKE_SOURCE_DIR}/src/addons/client_cvar_registry.cpp)

# ── test_toc_dependencies ────────────────────────────────────
# An addon's required dependencies as the client reads its TOC, which
# GetAddOnDependencies answers.
wowee_add_test(test_toc_dependencies
    SOURCES test_toc_dependencies.cpp ${CMAKE_SOURCE_DIR}/src/addons/toc_parser.cpp)

# ── test_trainer_service_list ────────────────────────────────
# The trainer window's list as the client keeps it: header rows per skill line,
# the shown rows first, and the type, skill line and collapse filters.
wowee_add_test(test_trainer_service_list
    SOURCES test_trainer_service_list.cpp ${CMAKE_SOURCE_DIR}/src/game/trainer_service_list.cpp)

# ── test_macro_eval ──────────────────────────────────────────
# What a macro shows, read out of its text as the client reads it: the commands
# kept and what the first applying one names.
wowee_add_test(test_macro_eval
    SOURCES test_macro_eval.cpp ${CMAKE_SOURCE_DIR}/src/game/macro_eval.cpp)

# ── test_macro_options ───────────────────────────────────────
# The macro conditional language as the client parses it: clauses, groups,
# units, "no", arguments and the condition table.
wowee_add_test(test_macro_options
    SOURCES test_macro_options.cpp ${CMAKE_SOURCE_DIR}/src/game/macro_options.cpp)

# ── test_quest_poi_icons ─────────────────────────────────────
# The client's 25-entry quest POI icon list: slots from the query response, the
# visible count, the marks pushed apart and the visible order.
wowee_add_test(test_quest_poi_icons
    SOURCES test_quest_poi_icons.cpp ${CMAKE_SOURCE_DIR}/src/game/quest_poi_icons.cpp)

# ── test_glyph_socket ────────────────────────────────────────
# A glyph against a socket: GlyphMatchesSocket and the placement check of
# PlaceGlyphInSocket. Header-only.
wowee_add_test(test_glyph_socket
    SOURCES test_glyph_socket.cpp)

# -- test_item_socket_count The socket count of the socketing window: template
# colours plus a prismatic enchantment. Header-only.
wowee_add_test(test_item_socket_count
    SOURCES test_item_socket_count.cpp)

# ── test_stat_tables ─────────────────────────────────────────
wowee_add_test(test_stat_tables
    SOURCES test_stat_tables.cpp)

# ── test_interface_file ──────────────────────────────────────
wowee_add_test(test_interface_file
    SOURCES test_interface_file.cpp)

# ── test_edit_lines ──────────────────────────────────────────
wowee_add_test(test_edit_lines
    SOURCES test_edit_lines.cpp)

# ── test_texture_variant ─────────────────────────────────────
wowee_add_test(test_texture_variant
    SOURCES test_texture_variant.cpp)

# ── test_tooltip_layout ──────────────────────────────────────
wowee_add_test(test_tooltip_layout
    SOURCES test_tooltip_layout.cpp)

# ── test_lua_numbers ─────────────────────────────────────────
add_executable(test_lua_numbers test_lua_numbers.cpp)
target_include_directories(test_lua_numbers PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_lua_numbers SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/extern/lua-5.1.5/src)
target_link_libraries(test_lua_numbers PRIVATE catch2_main lua51)
add_test(NAME lua_numbers COMMAND test_lua_numbers)
register_test_target(test_lua_numbers)

# ── test_spell_call ──────────────────────────────────────────
wowee_add_test(test_spell_call
    SOURCES test_spell_call.cpp)

# ── test_addon_load ──────────────────────────────────────────
wowee_add_test(test_addon_load
    SOURCES test_addon_load.cpp)

# ── test_container_place ─────────────────────────────────────
wowee_add_test(test_container_place
    SOURCES test_container_place.cpp)

# ── test_addon_files ─────────────────────────────────────────
wowee_add_test(test_addon_files
    SOURCES test_addon_files.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/tga_image.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_world_mouse ─────────────────────────────────────────
wowee_add_test(test_world_mouse
    SOURCES test_world_mouse.cpp)

# ── test_quest_link ──────────────────────────────────────────
wowee_add_test(test_quest_link
    SOURCES test_quest_link.cpp)

# ── test_replace_enchant ─────────────────────────────────────
wowee_add_test(test_replace_enchant
    SOURCES test_replace_enchant.cpp)

# ── test_binding_sets ────────────────────────────────────────
wowee_add_test(test_binding_sets
    SOURCES test_binding_sets.cpp)

# ── test_item_book ───────────────────────────────────────────
wowee_add_test(test_item_book
    SOURCES test_item_book.cpp)

# ── test_unit_field_events ───────────────────────────────────
wowee_add_test(test_unit_field_events
    SOURCES test_unit_field_events.cpp)

# ── test_alpha_gradient ──────────────────────────────────────
wowee_add_test(test_alpha_gradient
    SOURCES test_alpha_gradient.cpp)

# ── test_mouse_over ──────────────────────────────────────────
wowee_add_test(test_mouse_over
    SOURCES test_mouse_over.cpp)

# ── test_chunk_name ──────────────────────────────────────────
wowee_add_test(test_chunk_name
    SOURCES test_chunk_name.cpp)

# ── test_fizzle_sound ────────────────────────────────────────
wowee_add_test(test_fizzle_sound
    SOURCES test_fizzle_sound.cpp)

# ── test_cvar_ids ────────────────────────────────────────────
wowee_add_test(test_cvar_ids
    SOURCES test_cvar_ids.cpp)

# ── test_character_config ────────────────────────────────────
wowee_add_test(test_character_config
    SOURCES test_character_config.cpp ${CMAKE_SOURCE_DIR}/src/addons/client_cvar_registry.cpp)

# ── test_loading_tip ─────────────────────────────────────────
wowee_add_test(test_loading_tip
    SOURCES test_loading_tip.cpp)

# ── test_trade_skill_verb ────────────────────────────────────
wowee_add_test(test_trade_skill_verb
    SOURCES test_trade_skill_verb.cpp)

# ── test_edit_typing ─────────────────────────────────────────
# Header-only; SDL3 for the key codes it is held against.
add_executable(test_edit_typing test_edit_typing.cpp)
target_include_directories(test_edit_typing PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_edit_typing SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_edit_typing PRIVATE catch2_main SDL3::SDL3)
add_test(NAME edit_typing COMMAND test_edit_typing)
register_test_target(test_edit_typing)

# ── test_item_delta_lines ────────────────────────────────────
wowee_add_test(test_item_delta_lines
    SOURCES test_item_delta_lines.cpp)

# ── test_achievement_progress ────────────────────────────────
wowee_add_test(test_achievement_progress
    SOURCES test_achievement_progress.cpp)

# ── test_skill_list ──────────────────────────────────────────
wowee_add_test(test_skill_list
    SOURCES test_skill_list.cpp)

# ── test_font_flags ──────────────────────────────────────────
wowee_add_test(test_font_flags
    SOURCES test_font_flags.cpp)

# ── test_picture_cache ──────────────────────────────────────
wowee_add_test(test_picture_cache
    SOURCES test_picture_cache.cpp)

# ── test_reactive_spell ──────────────────────────────────────
wowee_add_test(test_reactive_spell
    SOURCES test_reactive_spell.cpp)

# ── test_trade_skill_list ────────────────────────────────────
wowee_add_test(test_trade_skill_list
    SOURCES test_trade_skill_list.cpp)

# ── test_unit_look ───────────────────────────────────────────
wowee_add_test(test_unit_look
    SOURCES test_unit_look.cpp)

# ── test_portrait_claims ─────────────────────────────────────
# Whose face a portrait texture shows, and the views that draw them.
# Header-only.
wowee_add_test(test_portrait_claims
    SOURCES test_portrait_claims.cpp)

# ── test_equipment_sets ──────────────────────────────────────
# The equipment manager's own sets. Header-only.
wowee_add_test(test_equipment_sets
    SOURCES test_equipment_sets.cpp)

# ── test_battleground_rules ──────────────────────────────────
# Who may enter a battleground. Header-only.
wowee_add_test(test_battleground_rules
    SOURCES test_battleground_rules.cpp)

# ── test_edit_history ────────────────────────────────────────
# The lines an edit box remembers. Header-only.
wowee_add_test(test_edit_history
    SOURCES test_edit_history.cpp)

# ── test_text_changes ────────────────────────────────────────
# What an edit box owes of OnTextChanged. Header-only.
wowee_add_test(test_text_changes
    SOURCES test_text_changes.cpp)

# ── test_macro_list ──────────────────────────────────────────
# The macros as the interface numbers them. Header-only.
wowee_add_test(test_macro_list
    SOURCES test_macro_list.cpp)

# ── test_glyph_tooltip ───────────────────────────────────────
# A glyph socket's tooltip. Header-only.
wowee_add_test(test_glyph_tooltip
    SOURCES test_glyph_tooltip.cpp)

# ── test_cursor_info ─────────────────────────────────────────
# What GetCursorInfo says of a spell. Header-only.
wowee_add_test(test_cursor_info
    SOURCES test_cursor_info.cpp)

# ── test_action_drop ─────────────────────────────────────────
# What the cursor holds against an action slot and a click into the world.
# Header-only.
wowee_add_test(test_action_drop
    SOURCES test_action_drop.cpp)

# ── test_latest_criteria ─────────────────────────────────────
# The statistics most recently updated that GetLatestUpdatedStats and
# GetLatestUpdatedComparisonStats read. Header-only.
wowee_add_test(test_latest_criteria
    SOURCES test_latest_criteria.cpp)

# ── test_chat_color_table ────────────────────────────────────
# The chat type colour table and its COLORS section. Header-only.
wowee_add_test(test_chat_color_table
    SOURCES test_chat_color_table.cpp)

# ── test_target_direction ────────────────────────────────────
# TargetDirectionEnemy/Friend's choice. Header-only.
wowee_add_test(test_target_direction
    SOURCES test_target_direction.cpp)

# ── test_vr_math ─────────────────────────────────────────────
# The headset's arithmetic (vr/vr_math.hpp): the per-eye projection with the
# scene's reversed depth, the controller ray on the interface's quad, the
# sticks, the snap turn and the panel that follows the head. Built and run
# whether or not wowee_vr is: none of it needs OpenXR.
wowee_add_test(test_vr_math
    SOURCES test_vr_math.cpp
            ${CMAKE_SOURCE_DIR}/src/vr/vr_math.cpp
            ${CMAKE_SOURCE_DIR}/src/rendering/camera.cpp
            ${TEST_COMMON_SOURCES})

# ── test_file_lru_cache ────────────────────────────────────────────────
# The asset manager's file cache: least recently read out first.
add_executable(test_file_lru_cache
    test_file_lru_cache.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_file_lru_cache PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_file_lru_cache SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_file_lru_cache PRIVATE catch2_main)
wowee_test_link_glm(test_file_lru_cache)
add_test(NAME file_lru_cache COMMAND test_file_lru_cache)
register_test_target(test_file_lru_cache)

# ── test_m2_sequence_table ─────────────────────────────────────────────
# M2AnimationTrack::SequenceTable: a record only where a sequence has keys.
wowee_add_test(test_m2_sequence_table
    SOURCES test_m2_sequence_table.cpp)

# ── test_bc_encode ─────────────────────────────────────────────────────
# The block encoder behind the Texture compression setting, checked through
# the BLP loader's own DXT decoder.
add_executable(test_bc_encode
    test_bc_encode.cpp
    ${TEST_COMMON_SOURCES}
    ${CMAKE_SOURCE_DIR}/src/pipeline/bc_encode.cpp
    ${CMAKE_SOURCE_DIR}/src/pipeline/blp_loader.cpp)
target_include_directories(test_bc_encode PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_bc_encode SYSTEM PRIVATE ${TEST_SYSTEM_INCLUDE_DIRS})
target_link_libraries(test_bc_encode PRIVATE catch2_main)
wowee_test_link_glm(test_bc_encode)
add_test(NAME bc_encode COMMAND test_bc_encode)
register_test_target(test_bc_encode)

# ── test_water_ripple ──
# The client ripples: header-only logic.
wowee_add_test(test_water_ripple SOURCES test_water_ripple.cpp)

# ── test_swim_wave ──
# A swimmer's waves: header-only logic.
wowee_add_test(test_swim_wave SOURCES test_swim_wave.cpp)

# ── test_rain_ripple ──
# Rain's rings on the traced water: header-only logic.
wowee_add_test(test_rain_ripple SOURCES test_rain_ripple.cpp)

# ── test_rt_unit_cast ──
# Which units cast traced shadows: header-only logic.
wowee_add_test(test_rt_unit_cast SOURCES test_rt_unit_cast.cpp)
# ── test_loading_screen_route ────────────────────────
# A ship's crossing on its loading screen.
wowee_add_test(test_loading_screen_route
    SOURCES test_loading_screen_route.cpp)

# ── test_transport_physics ───────────────────────────
# A ship's sway on its route.
wowee_add_test(test_transport_physics
    SOURCES test_transport_physics.cpp)

# ── test_object_effect ───────────────────────────────
# A model's object effects.
wowee_add_test(test_object_effect
    SOURCES test_object_effect.cpp)

# ── test_keys_held_into_typing ───────────────────────
# A key held as a line is begun.
wowee_add_test(test_keys_held_into_typing
    SOURCES test_keys_held_into_typing.cpp)

# ── test_water_motes ─────────────────────────────────
# What floats in the water about the camera.
wowee_add_test(test_water_motes
    SOURCES test_water_motes.cpp)

# ── test_smart_pivot ─────────────────────────────────
# The camera's smart pivot.
wowee_add_test(test_smart_pivot
    SOURCES test_smart_pivot.cpp)

# ── test_model_claims ────────────────────────────────
# The models tiles on their way count on.
wowee_add_test(test_model_claims
    SOURCES test_model_claims.cpp)

# ── test_model_frame_pose ────────────────────────────
# A UI model frame's pose and the DDC screen.
wowee_add_test(test_model_frame_pose
    SOURCES test_model_frame_pose.cpp)

# ── test_layout_cache ────────────────────────────────
# layout-local.txt, the frames the player placed.
wowee_add_test(test_layout_cache
    SOURCES test_layout_cache.cpp)

# ── test_minimap_art ─────────────────────────────────
# The minimap's replaceable textures.
wowee_add_test(test_minimap_art
    SOURCES test_minimap_art.cpp)

# ── test_paper_ui_tab ────────────────────────────────────────
# Tab on the login screen moves one field a press, not two or three.
add_executable(test_paper_ui_tab
    test_paper_ui_tab.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/paper_ui.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/text_edit.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/interface_fonts.cpp
)
target_include_directories(test_paper_ui_tab PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_paper_ui_tab SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_paper_ui_tab PRIVATE catch2_main imgui)
add_test(NAME paper_ui_tab COMMAND test_paper_ui_tab)
register_test_target(test_paper_ui_tab)

# ── test_draw_list_append ────────────────────────────────────
# The minimap's blips put after the map at the Minimap frame's place (T603).
add_executable(test_draw_list_append
    test_draw_list_append.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/draw_list_append.cpp
)
target_include_directories(test_draw_list_append PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_draw_list_append SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_draw_list_append PRIVATE catch2_main imgui)
add_test(NAME draw_list_append COMMAND test_draw_list_append)
register_test_target(test_draw_list_append)

# ── test_mpq_archive_set ──────────────────────────────────────────────
# The installed client's archives read in place: load order, zlib sectors,
# single units, deletion markers, listfiles.
wowee_add_test(test_mpq_archive_set
    SOURCES test_mpq_archive_set.cpp ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/mpq_archive_set.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/chunk_cache.cpp)
target_link_libraries(test_mpq_archive_set PRIVATE ZLIB::ZLIB)

# ── test_chunk_cache ──────────────────────────────────────────────────
# The streaming data mode's local copy: chunks fetched only when a read needs
# them, consecutive ones in one request, the bitmap of what is there kept
# across restarts and thrown away for another version of the file, failed
# fetches leaving nothing marked. (The MPQ reader over it: test_mpq_archive_set.)
wowee_add_test(test_chunk_cache
    SOURCES test_chunk_cache.cpp ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/pipeline/chunk_cache.cpp)

# ── test_eax_reverb ──────────────────────────────────────────
# The world's reverb: the OFF preset is silence, a preset's tail and decay.
wowee_add_test(test_eax_reverb
    SOURCES test_eax_reverb.cpp
            ${CMAKE_SOURCE_DIR}/src/audio/eax_reverb.cpp
            ${CMAKE_SOURCE_DIR}/src/pipeline/dbc_loader.cpp
            ${TEST_COMMON_SOURCES})

# ── test_nearest_enemy_filter ─────────────────────────────────────────
# TargetNearestEnemy's filter: attackable, alive, not flagged dead, not lying
# dead.
wowee_add_test(test_nearest_enemy_filter
    SOURCES test_nearest_enemy_filter.cpp)

# ── test_keybinding_defaults ─────────────────────────────────
# The client's own key defaults against 3.3.5's DefaultBindings.wtf: I is the
# Dungeon Finder, and a settings file that spells out the old J/I pair is moved.
add_executable(test_keybinding_defaults
    test_keybinding_defaults.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/keybinding_manager.cpp
    ${TEST_COMMON_SOURCES})
target_include_directories(test_keybinding_defaults PRIVATE ${TEST_INCLUDE_DIRS})
target_include_directories(test_keybinding_defaults SYSTEM PRIVATE
    ${TEST_SYSTEM_INCLUDE_DIRS}
    ${CMAKE_SOURCE_DIR}/extern/imgui
)
target_link_libraries(test_keybinding_defaults PRIVATE catch2_main imgui)
add_test(NAME keybinding_defaults COMMAND test_keybinding_defaults)
register_test_target(test_keybinding_defaults)

# Which casts' delays and channels the client acts on (cast_event_gate.hpp).
wowee_add_test(test_cast_event_gate SOURCES test_cast_event_gate.cpp)

# A combat log's delta on predicted health (power_prediction.hpp).
wowee_add_test(test_predicted_health SOURCES test_predicted_health.cpp)

# CalculateAuctionDeposit's arithmetic (auction_deposit.hpp).
wowee_add_test(test_auction_deposit SOURCES test_auction_deposit.cpp)

# The character screen's create / delete / login-failed results
# (char_screen_results.hpp). Header-only.
wowee_add_test(test_char_screen_results SOURCES test_char_screen_results.cpp)

# The cursor table looked up by art name (ui/cursor_art.hpp).
wowee_add_test(test_cursor_art SOURCES test_cursor_art.cpp)

# The physics waves' JONSWAP spectrum and dispersion (wave_spectrum.hpp).
# Header-only.
wowee_add_test(test_wave_spectrum SOURCES test_wave_spectrum.cpp)

# A thunderstorm's lightning lighting up the world (lightning_flash.hpp):
# the strike's shape, when the weather strikes, what it lights. Header-only.
wowee_add_test(test_lightning_flash SOURCES test_lightning_flash.cpp)

# Waves coming into shallow water: finite-depth dispersion, shoaling,
# refraction and McCowan's breaking limit (shallow_water.hpp). Header-only.
wowee_add_test(test_shallow_water SOURCES test_shallow_water.cpp)

# The traced water's waves on the CPU, which swimmers, boats and the camera
# ride (wave_surface.hpp): the surface over a point found by inverting the
# Gerstner displacement, none where the water has no waves. Header-only.
wowee_add_test(test_wave_surface SOURCES test_wave_surface.cpp)

# The tessellated water's curve and the rings' and wakes' heights against the
# slopes the water shades with, and how they settle (water_tessellation.hpp,
# water_interaction.glsli). Header-only.
wowee_add_test(test_water_tessellation SOURCES test_water_tessellation.cpp)

# ── Shared objects for the sources tests compile from the game ────────────
# This must stay the last thing in this file: it walks every registered test.
#
# Tests list the game's own sources they need (src/network/packet.cpp,
# src/pipeline/adt_loader.cpp, the Lua interpreter's C files, ...) and each
# executable used to compile its own copy: 261 such copies, 13 of packet.cpp
# alone, two thirds of a clean build's objects on CI. Here every such source is
# compiled once per build flavour - the include directories, definitions,
# options, features and libraries of the test that asks for it - as an OBJECT
# library, and the test links that object instead. Tests that ask for the same
# source with the same flavour share one object; a test with a flavour of its
# own still gets its own, so nothing is compiled differently than before.
#
# Targets whose build properties are generator expressions (test_game_replay,
# which takes wowee's own) are left as they are.
function(wowee_share_test_sources)
    get_property(_targets GLOBAL PROPERTY WOWEE_ALL_TEST_TARGETS)
    list(REMOVE_DUPLICATES _targets)
    set(_shared 0)
    set(_libraries 0)
    foreach(_t IN LISTS _targets)
        if(NOT TARGET ${_t})
            continue()
        endif()
        get_target_property(_type ${_t} TYPE)
        if(NOT _type STREQUAL "EXECUTABLE")
            continue()
        endif()
        set(_flavour "")
        set(_skip FALSE)
        foreach(_p INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS COMPILE_FEATURES LINK_LIBRARIES
                   C_STANDARD CXX_STANDARD INTERPROCEDURAL_OPTIMIZATION_RELEASE)
            get_target_property(_v ${_t} ${_p})
            if(NOT _v)
                set(_v "")
            endif()
            if(_v MATCHES "\\$<")
                set(_skip TRUE)
            endif()
            string(APPEND _flavour "${_p}=${_v};")
        endforeach()
        if(_skip)
            continue()
        endif()
        string(MD5 _hash "${_flavour}")
        string(SUBSTRING "${_hash}" 0 10 _hash)
        get_target_property(_sources ${_t} SOURCES)
        set(_kept "")
        set(_objects "")
        foreach(_s IN LISTS _sources)
            if(_s MATCHES "\\$<" OR NOT IS_ABSOLUTE "${_s}"
               OR NOT _s MATCHES "^${CMAKE_SOURCE_DIR}/(src|extern)/"
               OR NOT _s MATCHES "\\.(c|cc|cpp|cxx|mm)$"
               OR _s MATCHES "/catch2/")
                list(APPEND _kept "${_s}")
                continue()
            endif()
            file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}" "${_s}")
            string(MAKE_C_IDENTIFIER "${_rel}" _id)
            set(_lib "wtobj_${_hash}_${_id}")
            if(NOT TARGET ${_lib})
                add_library(${_lib} OBJECT "${_s}")
                foreach(_p COMPILE_DEFINITIONS COMPILE_OPTIONS COMPILE_FEATURES
                           C_STANDARD CXX_STANDARD INTERPROCEDURAL_OPTIMIZATION_RELEASE)
                    get_target_property(_v ${_t} ${_p})
                    if(_v)
                        set_property(TARGET ${_lib} PROPERTY ${_p} "${_v}")
                    endif()
                endforeach()
                # The test's include directories: its own tree's as they are,
                # the rest (extern, packages) as system ones, as the tests mark
                # them, so a vendored header's warnings stay out of -Werror.
                get_target_property(_dirs ${_t} INCLUDE_DIRECTORIES)
                if(_dirs)
                    foreach(_d IN LISTS _dirs)
                        if(_d MATCHES "^${CMAKE_SOURCE_DIR}/(include|src|tests)(/|$)")
                            target_include_directories(${_lib} PRIVATE "${_d}")
                        else()
                            target_include_directories(${_lib} SYSTEM PRIVATE "${_d}")
                        endif()
                    endforeach()
                endif()
                # The libraries only for their usage requirements (includes,
                # definitions); an object library links nothing.
                get_target_property(_libs ${_t} LINK_LIBRARIES)
                if(_libs)
                    foreach(_l IN LISTS _libs)
                        if(TARGET ${_l})
                            target_link_libraries(${_lib} PRIVATE ${_l})
                        endif()
                    endforeach()
                endif()
                if(WOWEE_ENABLE_ASAN AND NOT MSVC)
                    target_compile_options(${_lib} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
                endif()
                math(EXPR _libraries "${_libraries} + 1")
            endif()
            list(APPEND _objects "$<TARGET_OBJECTS:${_lib}>")
            math(EXPR _shared "${_shared} + 1")
        endforeach()
        if(_objects)
            set_property(TARGET ${_t} PROPERTY SOURCES ${_kept} ${_objects})
        endif()
    endforeach()
    message(STATUS "Test sources shared: ${_shared} uses compiled as ${_libraries} objects")
endfunction()
wowee_share_test_sources()

# The MCP server (--mcp, docs/MCP_SERVER.md), in four: what is read off its
# socket and who is let in; the protocol, the arguments and what is kept out of
# the answers; what it does not do; and the parts at work - the socket, the
# threads, the token's file, the ways it walks. Only the server's own sources:
# what has the game behind it is not tested here.
wowee_add_test(test_mcp_http
    SOURCES test_mcp_http.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/http_auth.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/http_message.cpp)
wowee_add_test(test_mcp_rpc
    SOURCES test_mcp_rpc.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/json_rpc.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/lua_error.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/redact.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/schema.cpp)
wowee_add_test(test_mcp_guard
    SOURCES test_mcp_guard.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/options.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/send_guard.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/social.cpp)
wowee_add_test(test_mcp_server
    SOURCES test_mcp_server.cpp ${TEST_COMMON_SOURCES}
            ${CMAKE_SOURCE_DIR}/src/mcp/http_auth.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/http_message.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/http_server.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/image.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/main_queue.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/script.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/token_file.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/walk_planner.cpp
            ${CMAKE_SOURCE_DIR}/src/mcp/world_probe.cpp)
target_link_libraries(test_mcp_server PRIVATE OpenSSL::Crypto)

# No weather drawn on the screen by the interface: the world's rain is the
# only rain (test_no_screen_weather.cpp). Reads the sources.
wowee_add_test(test_no_screen_weather
    SOURCES test_no_screen_weather.cpp)

# ── test_source_dir ──────────────────────────────────
# The tree a test reads is the one CTest names as it runs (test_support.hpp).
wowee_add_test(test_source_dir SOURCES test_source_dir.cpp)

# Where the tree is, told to every test as it runs rather than built into its
# objects: a path compiled in is the tree the object was first built in, and a
# compiler cache hands that object to every other checkout (test_support.hpp,
# sourceDir()).
get_property(_wowee_all_tests DIRECTORY PROPERTY TESTS)
if(_wowee_all_tests)
    set_property(TEST ${_wowee_all_tests} APPEND PROPERTY ENVIRONMENT "WOWEE_SOURCE_DIR=${CMAKE_SOURCE_DIR}")
endif()

# Every script run with cmake -P sets its policies first: CMake 4 has only the
# new behaviour and cannot show a 3.x failure by running one.
add_test(NAME cmake_scripts_set_policies
         COMMAND ${CMAKE_COMMAND} "-DSRC=${CMAKE_SOURCE_DIR}"
                 -P ${CMAKE_SOURCE_DIR}/cmake/check_script_policies.cmake)

# No test finds the player's own per-user folders (test_user_paths.hpp).
wowee_add_test(test_user_paths_sandboxed
    SOURCES test_user_paths_sandboxed.cpp ${CMAKE_SOURCE_DIR}/src/core/config_paths.cpp
            ${TEST_COMMON_SOURCES})

# What the ctest fixture records the player's folders with
# (cmake/test_user_paths.cmake). Not a test of its own.
add_executable(wowee_user_paths_guard user_paths_guard.cpp)
target_include_directories(wowee_user_paths_guard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/include)
target_compile_features(wowee_user_paths_guard PRIVATE cxx_std_20)

# Per-user folders of their own for every test, and the guard that the
# player's real ones stay as they were (cmake/WoweeTestSandbox.cmake).
wowee_sandbox_directory_tests()
