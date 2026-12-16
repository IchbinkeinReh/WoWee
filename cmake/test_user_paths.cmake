# The two ends of the ctest fixture in WoweeTestSandbox.cmake.
#
#   MODE=setup  empty SANDBOX, make each sandboxed test's folders (listed in
#               SANDBOX.tests.txt), and record the player's folders (ROOTS,
#               separated by |) - name, size and last-write time of every
#               file.
#   MODE=check  record them again; any file added, removed or changed fails
#               the run and is named. Nothing in ROOTS is ever written.
#
# The recording is GUARD's (tests/user_paths_guard.cpp), not a loop here: a
# player's folder can hold an extracted game - 200k files, minutes to stat
# from cmake, and the 3.3.5a data has a file name with an unmatched opening
# square bracket, which splits a CMake list in the wrong place.

# Run with cmake -P, where no project sets the policies: without this a CMake
# 3.x leaves them unset (an `IN_LIST` here was "Unknown arguments" on the
# Linux CI); CMake 4 only has the new behaviour, which hid it on Windows.
cmake_minimum_required(VERSION 3.15)

set(_snapshot "${SANDBOX}.user_roots.txt")

if(NOT GUARD OR NOT EXISTS "${GUARD}")
    message(FATAL_ERROR "the guard program is not built (${GUARD}): build the tests first")
endif()

if(MODE STREQUAL "setup")
    file(REMOVE_RECURSE "${SANDBOX}")
    file(MAKE_DIRECTORY "${SANDBOX}")
    if(EXISTS "${SANDBOX}.tests.txt")
        file(STRINGS "${SANDBOX}.tests.txt" _tests)
        foreach(_t IN LISTS _tests)
            if(_t STREQUAL "")
                continue()
            endif()
            file(MAKE_DIRECTORY "${SANDBOX}/${_t}/AppData/Roaming" "${SANDBOX}/${_t}/AppData/Local"
                                "${SANDBOX}/${_t}/home" "${SANDBOX}/${_t}/config")
        endforeach()
    endif()
    execute_process(COMMAND "${GUARD}" setup "${_snapshot}" "${ROOTS}" RESULT_VARIABLE _rc)
    if(_rc)
        message(FATAL_ERROR "could not record the player's folders")
    endif()
elseif(MODE STREQUAL "check")
    execute_process(COMMAND "${GUARD}" check "${_snapshot}" "${ROOTS}" RESULT_VARIABLE _rc)
    if(_rc)
        message(FATAL_ERROR "the player's own wowee folders changed during the run (named above)")
    endif()
else()
    message(FATAL_ERROR "MODE must be setup or check")
endif()
