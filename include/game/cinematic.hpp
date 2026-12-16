#pragma once

// A cinematic, as the client plays one (SMSG_TRIGGER_CINEMATIC).
//
// The client starts it: the CinematicSequences row, its sound (a CINEMATIC
// sound, with Sound_EnableMusic), its first camera, the client in the cinematic
// - and, with an active player, the screen fading to black over a quarter of a
// second. Black, the client stops the world's music and ambience, says
// CINEMATIC_START and starts the camera: the CinematicCamera row's model,
// placed at its origin and facing; the world loaded around it; its clock from
// now; CMSG_NEXT_CINEMATIC_CAMERA; the row's sound (RACIALCINEMATIC); and the
// screen back from black over a quarter second. A camera that will not start
// ends the cinematic.
//
// The camera's animation run out holds its last frame and fades to black; then
// its sound stops and the next of the sequence's eight cameras starts the same
// way, or - none left - the cinematic ends: CINEMATIC_STOP, the world camera
// back to the player, the world loaded around them, the sequence's sound
// stopped, CMSG_COMPLETE_CINEMATIC, out of the cinematic, and back from black.
//
// StopCinematic, which CinematicFrame calls for the key bound to
// TOGGLEGAMEMENU, stops the camera's sound and fades to black, then ends it the
// same way.
//
// The fade (each frame): its clock starts the first frame it is drawn; to black
// it is elapsed / duration black, back from black the rest; the frame it
// reaches its end it is fully there, and the frame after it calls whoever asked
// for it - a fade back from black then goes, a fade to black stays black until
// something fades it back. Asking for a fade to black anew starts it again from
// clear; a fade back from black is only asked of a screen that is faded.

#include <array>
#include <cstdint>
#include <optional>
#include <string>

#include <glm/glm.hpp>

namespace wowee::game::cinematic {

/// A CinematicSequences row: its sound and its eight cameras.
struct SequenceRow {
    uint32_t soundId = 0;
    std::array<uint32_t, 8> cameras{};
};

/// A CinematicCamera row: the camera model, its sound, and where the model is
/// placed and which way it faces.
struct CameraRow {
    uint32_t id = 0;
    std::string model;
    uint32_t soundId = 0;
    glm::vec3 origin{0.0f};
    float facing = 0.0f;
};

/// How long each of the cinematic's fades takes.
constexpr float kFadeSeconds = 0.25f;

/// The black over the screen.
class ScreenFade {
public:
    enum class Mode : uint8_t { Hold, FromBlack, ToBlack };
    /// What to do once a fade is done.
    enum class Then : uint8_t { Nothing, StartCamera, NextCamera, End };

    /// Anew, from clear to black over `seconds`.
    void toBlack(float seconds, Then then);
    /// From black to clear over `seconds`, if the screen is faded at all; at
    /// once for none. Returns what to do now, for a fade over at once.
    Then fromBlack(float seconds, Then then);
    /// One frame at `nowMs`: how black the screen is (0..1), and - the frame
    /// after a fade reached its end - what its asker does now.
    Then frame(uint32_t nowMs);

    [[nodiscard]] bool active() const { return active_; }
    [[nodiscard]] float alpha() const { return alpha_; }
    [[nodiscard]] Mode mode() const { return mode_; }

private:
    bool active_ = false;   ///< The black is there
    Mode mode_ = Mode::Hold;
    float seconds_ = 0.0f;
    bool started_ = false;  ///< Its clock runs
    uint32_t startMs_ = 0;
    bool reached_ = false;  ///< At its end, the asker next frame
    Then then_ = Then::Nothing;
    float alpha_ = 0.0f;
};

/// What a cinematic needs of the client around it.
class Host {
public:
    virtual ~Host() = default;
    virtual std::optional<SequenceRow> sequenceRow(uint32_t id) = 0;
    virtual std::optional<CameraRow> cameraRow(uint32_t id) = 0;
    /// The active player exists.
    virtual bool hasActivePlayer() = 0;
    /// Which InCinematic answers.
    virtual void setInCinematic(bool in) = 0;
    /// As the screen is black: the world's music and ambience stop.
    virtual void stopWorldSounds() = 0;
    virtual void fireStart() = 0;  ///< CINEMATIC_START
    virtual void fireStop() = 0;   ///< CINEMATIC_STOP
    /// The sequence's sound, a CINEMATIC one, where Sound_EnableMusic is on -
    /// the music stopped for it.
    virtual void playSequenceSound(uint32_t soundId) = 0;
    virtual void stopSequenceSound() = 0;
    /// The camera's sound (RACIALCINEMATIC), the music stopped first.
    virtual void playCameraSound(uint32_t soundId) = 0;
    virtual void stopCameraSound() = 0;
    /// The camera model loaded, placed, and with a camera; the length of the
    /// animation it plays in ms, or none.
    virtual std::optional<uint32_t> loadCamera(const CameraRow& row) = 0;
    /// The world camera where the camera is `timeMs` into its animation.
    virtual void poseCamera(uint32_t timeMs) = 0;
    /// The world loaded around the camera, and around the player once it is
    /// back on them (which wait for it).
    virtual bool cameraAreaReady() = 0;
    virtual bool playerAreaReady() = 0;
    /// The world camera back on the player.
    virtual void releaseCamera() = 0;
    virtual void sendNextCamera() = 0;  ///< CMSG_NEXT_CINEMATIC_CAMERA
    virtual void sendComplete() = 0;    ///< CMSG_COMPLETE_CINEMATIC
};

/// The cinematic's course.
class Director {
public:
    explicit Director(Host& host) : host_(host) {}

    /// SMSG_TRIGGER_CINEMATIC's sequence.
    void start(uint32_t sequenceId, uint32_t nowMs);
    /// StopCinematic.
    void stop(uint32_t nowMs);
    /// One frame.
    void update(uint32_t nowMs);
    /// Back to nothing at all, saying nothing to the host (the world gone).
    void reset();

    enum class State : uint8_t {
        Idle,
        FadingOut,     ///< to black before the first camera
        LoadingCamera, ///< black, the world loading around the camera
        Playing,       ///< the camera flies
        LoadingPlayer, ///< ended, black, the world loading around the player
    };
    [[nodiscard]] State state() const { return state_; }
    /// How black the screen is, 0..1.
    [[nodiscard]] float fadeAlpha() const { return fade_.active() ? fade_.alpha() : 0.0f; }
    /// Whether the world camera is the cinematic's.
    [[nodiscard]] bool cameraActive() const { return cameraLoaded_; }
    /// Where the camera is in its animation, ms.
    [[nodiscard]] uint32_t cameraTimeMs() const { return cameraTimeMs_; }
    [[nodiscard]] const std::optional<CameraRow>& camera() const { return camera_; }
    [[nodiscard]] uint32_t cameraIndex() const { return cameraIndex_; }

private:
    bool beginCamera(uint32_t nowMs);
    void end(uint32_t nowMs);
    void finishEnd(uint32_t nowMs);
    void act(ScreenFade::Then then, uint32_t nowMs);

    Host& host_;
    State state_ = State::Idle;
    ScreenFade fade_;
    std::optional<SequenceRow> sequence_;
    std::optional<CameraRow> camera_;
    uint32_t cameraIndex_ = 0;
    bool cameraLoaded_ = false;
    uint32_t cameraDurationMs_ = 0;
    uint32_t cameraStartMs_ = 0;
    uint32_t cameraTimeMs_ = 0;
    bool cameraEnded_ = false;  ///< The client came for this camera
};

}  // namespace wowee::game::cinematic
