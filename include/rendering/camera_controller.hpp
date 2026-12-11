#pragma once

#include "core/ground_coming.hpp"
#include "rendering/keys_held_into_typing.hpp"
#include "rendering/camera_pivot.hpp"

#include "rendering/camera_shake.hpp"
#include "rendering/smart_pivot.hpp"
#include "rendering/camera_smooth.hpp"
#include "rendering/camera.hpp"
#include "game/vehicle_camera.hpp"
#include "rendering/collision_walk.hpp"
#include "rendering/mover_report.hpp"
#include "core/input.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <vector>
#include <functional>
#include <cmath>
#include <optional>
#include <string>

namespace wowee {
namespace rendering {

class TerrainManager;
class WMORenderer;
class M2Renderer;
class WaterRenderer;

class CameraController {
public:
    CameraController(Camera* camera);

    void update(float deltaTime);
    void processMouseMotion(const SDL_MouseMotionEvent& event);
    void processMouseButton(const SDL_MouseButtonEvent& event);
    void releaseMouseCapture();

    void setMovementSpeed(float speed) { movementSpeed = speed; }
    /// Both bases at once, on the ratio the shipped look slider keeps between
    /// them: it writes cameraPitchMoveSpeed as half the yaw it is drawn with,
    /// and the two factors - 0.00125 against 1/600 - turn that half into two
    /// thirds in this client's base units.
    void setMouseLook(float yawDegreesPerMovement) {
        mouseSensitivity = yawDegreesPerMovement;
        mousePitchSensitivity = yawDegreesPerMovement * (2.0f / 3.0f);
    }
    /// The pitch alone, for a write that names only cameraPitchMoveSpeed - the
    /// console command, or an addon - where there is no yaw to take a share of.
    void setMousePitchSensitivity(float sensitivity) { mousePitchSensitivity = sensitivity; }
    /// Degrees turned per movement of the mouse, aspect pair included, and the
    /// same for pitch. Out of line because the pair comes off the camera.
    [[nodiscard]] float getMouseSensitivity() const;
    [[nodiscard]] float getMousePitchSensitivity() const;
    void setInvertMouse(bool invert) { invertMouse = invert; }
    [[nodiscard]] bool isInvertMouse() const { return invertMouse; }
    /// The yaw's own switch, which the original client keeps apart from the
    /// pitch's: its mouse-look handler turns the view with
    /// -(mouseInvertYaw ? -1 : 1 * yawDelta) and tips it with
    /// (mouseInvertPitch ? -1 : 1 * pitchDelta) two calls later (0x006020b0),
    /// so neither cvar says anything about the other axis.
    void setInvertYaw(bool invert) { invertYaw = invert; }
    [[nodiscard]] bool isInvertYaw() const { return invertYaw; }
    /// How far back the camera may be pulled (0x006000e0): cameraDistanceMax
    /// (15) times cameraDistanceMaxFactor, held to 50. The schema's
    /// cameramaxdistance row counts the yards of the factor at the default
    /// cameraDistanceMax, and kClientCVars scales cameraDistanceMaxFactor onto it.
    void setMaxDistanceFactor(float factor) {
        maxDistanceFactor_ = std::clamp(factor, 0.0f, kMaxDistanceFactorLimit);
    }
    /// cameraDistanceMax, 0..50 as the client registers it.
    void setDistanceMax(float yards) { distanceMax_ = std::clamp(yards, 0.0f, MAX_DISTANCE_EXTENDED); }
    [[nodiscard]] float maxDistanceFactor() const { return maxDistanceFactor_; }
    [[nodiscard]] bool isExtendedZoom() const { return extendedZoom_; }
    void setEnabled(bool enabled) { this->enabled = enabled; }
    void setTerrainManager(TerrainManager* tm) { terrainManager = tm; }
    void setWMORenderer(WMORenderer* wmo) { wmoRenderer = wmo; }
    void setM2Renderer(M2Renderer* m2) { m2Renderer = m2; }
    void setWaterRenderer(WaterRenderer* wr) { waterRenderer = wr; }

    /// Holds the view still while something else owns the finger that is
    /// moving the mouse. The on-screen stick is that something: SDL reports the
    /// first finger as a held left button wherever it goes, and without this
    /// the camera spins every time the player walks.
    void setRotationSuppressed(bool suppressed) { rotationSuppressed_ = suppressed; }
    /// Holds the movement keys while a cinematic plays: CinematicFrame takes
    /// every key the client is given then (its OnKeyDown), so none moves the
    /// character.
    void setCinematicKeysHeld(bool held) { cinematicKeysHeld_ = held; }

    /// Turns the view by a drag this controller never saw as a mouse.
    ///
    /// SDL reports only the first finger as a mouse, so with a thumb on the
    /// movement stick a second finger dragging to look produces nothing at all.
    /// The touch controls read that finger themselves and hand the movement
    /// here, in the same pixels and through the same sensitivity and limits a
    /// mouse drag goes through.
    void applyLookDelta(float dxPixels, float dyPixels);

    /// While a finger is steering, the character faces where the view does -
    /// what holding the right mouse button means on a desktop.
    void setSteering(bool steering) { steering_ = steering; }

    /// A wheel notch is CAMERAZOOMIN / CAMERAZOOMOUT, CameraZoomIn(1.0) and
    /// CameraZoomOut(1.0) (Bindings.xml): a yard each way, as zoomStep.
    void processMouseWheel(float delta);
    /// The player's distance in by `yards` (out for less than 0), held to the
    /// limits the wheel is - at once, as a view move steps it.
    void zoomBy(float yards);
    /// CameraZoomIn / CameraZoomOut (0x006017e0 / 0x00601840 -> 0x005ff950 /
    /// 0x005ffa60): the view moves in (out for less than 0) at
    /// cameraDistanceMoveSpeed for as long as `yards` takes at it, the same
    /// either way. Another step the same way before it ends lengthens it; one
    /// the other way stops it where it is.
    void zoomStep(float yards, float rate = kDistanceMoveSpeed);
    /// cameraDistanceMoveSpeed's default, yards a second (0x005fd910).
    static constexpr float kDistanceMoveSpeed = 8.33f;
    void setFollowTarget(glm::vec3* target);
    void setDefaultSpawn(const glm::vec3& position, float yawDeg, float pitchDeg) {
        defaultPosition = position;
        defaultYaw = yawDeg;
        defaultPitch = pitchDeg;
    }

    void reset();
    /// The camera's distance and pitch as the client saves them on leaving
    /// the world (0x005ff320, cameraSavedDistance / cameraSavedPitch) and puts
    /// back when it is reset on entering it (0x005ff3e0, the distance held to
    /// 0..50).
    [[nodiscard]] float savedDistance() const { return userTargetDistance; }
    [[nodiscard]] float savedPitch() const { return pitch; }
    /// The vehicle mode's distance (cameraSavedVehicleDistance, -1 for none).
    [[nodiscard]] float savedVehicleDistance() const { return savedVehicleDistance_; }
    void restoreSavedVehicleDistance(float distance) { savedVehicleDistance_ = distance; }
    void restoreSaved(float distance, float pitchDeg) {
        userTargetDistance = currentDistance = clampedZoomDistance(std::clamp(distance, 0.0f, 50.0f));
        pitch = pitchDeg;
        // The view is only turned where something turns it: reset() had turned
        // it to the spawn's own pitch, and it stayed there while the camera
        // was kept, and read, at this one until the first turn by the mouse.
        if (camera) camera->setRotation(yaw, pitch);
    }
    /// Put the unit at `pos`; it then falls from there unless on ground
    /// (portMove), not when `onTransport` - 0x00988370 starts no fall for a
    /// passenger (+0x44 & 0x200).
    void teleportTo(const glm::vec3& pos, bool onTransport = false);
    void setOnlineMode(bool online) { onlineMode = online; }

    // Last known safe position (grounded, not falling)
    [[nodiscard]] bool hasLastSafePosition() const { return hasLastSafe_; }
    [[nodiscard]] const glm::vec3& getLastSafePosition() const { return lastSafePos_; }
    void startIntroPan(float durationSec = 2.8f, float orbitDegrees = 140.0f);
    [[nodiscard]] bool isIntroActive() const { return introActive; }
    [[nodiscard]] bool isIdleOrbit() const { return idleOrbit_; }
    void setIdleOrbitEnabled(bool enabled) {
        idleOrbitEnabled_ = enabled;
        if (!enabled && idleOrbit_) {
            introActive = false;
            idleOrbit_ = false;
            idleTimer_ = 0.0f;
        }
    }
    [[nodiscard]] bool isIdleOrbitEnabled() const { return idleOrbitEnabled_; }

    [[nodiscard]] float getMovementSpeed() const { return movementSpeed; }
    [[nodiscard]] const glm::vec3& getDefaultPosition() const { return defaultPosition; }
    [[nodiscard]] bool isMoving() const;
    /// The speed the followed character moved at this frame by its own
    /// locomotion - run, walk, backpedal, swim or flight speed, whichever was
    /// applied - in yards a second; zero standing. What the client's
    /// CMovement::GetCurrentSpeed (FUN_00987570) gives its movement animation.
    [[nodiscard]] float getLocomotionSpeed() const { return locomotionSpeed_; }
    [[nodiscard]] float getYaw() const { return yaw; }
    [[nodiscard]] float getPitch() const { return pitch; }
    [[nodiscard]] float getFacingYaw() const { return facingYaw; }
    [[nodiscard]] float getTravelYaw() const { return travelYaw_; }
    [[nodiscard]] bool isThirdPerson() const { return thirdPerson; }
    [[nodiscard]] bool isFirstPersonView() const { return thirdPerson && (userTargetDistance <= MIN_DISTANCE + 0.15f); }
    [[nodiscard]] bool isGrounded() const { return grounded; }
    [[nodiscard]] bool isJumping() const { return !grounded && verticalVelocity > 0.0f; }
    // A swimming character is not grounded and is not rising, but it is not
    // falling either - treating it as falling made leaving the water register as
    // a hard landing.
    [[nodiscard]] bool isFalling() const { return !grounded && !swimming && verticalVelocity <= 0.0f; }
    /// How long it has been off the ground: zero on it, in water and in flight.
    [[nodiscard]] float airborneSeconds() const { return airborneSeconds_; }
    /// +0x44 0x2000, falling far, as the fall step sets it (0x007612b0): half
    /// a second into a fall off a ledge, a ninth of a yard below where a jump
    /// began.
    [[nodiscard]] bool isFallingFar() const {
        return !grounded && !swimming && !isFlightAirborne() && portMover_.falling && portMover_.fallingFar;
    }
    /// The placed fall queued for the active mover (0x006eccf0, event 9):
    /// on its next step it starts to fall from where it is unless it stands
    /// on ground, swims, flies or is rooted.
    void queuePlacedFall() { portPlacedFall_ = true; }
    /// Whatever fall it was in is over, with no landing (0x00988490, which
    /// clears FALLING and FALLING_FAR): a spline takes it (0x006ed7e0 ->
    /// 0x006e9980 ahead of 0x006eb680), or it is put somewhere else. Where
    /// and when the fall began goes with it: kept, the fall went on after a
    /// flight as the client's curve has it from there - back up to within ten
    /// yards of the height it had begun at, forty over the landing place.
    void endFall();
    /// The unit the keys move is another from here: a fall under way was the
    /// other one's.
    void newMover();

    // Call every frame while riding a transport that forces Z to a locked value
    // externally (e.g. the Deeprun Tram, which has no real floor mid-tunnel).
    // Without this, gravity keeps integrating verticalVelocity every frame since
    // grounded never goes true on a moving M2 deck, even though the position
    // itself is being overwritten and looks static - the huge fall speed that
    // silently built up over the whole ride would then unleash all at once the
    // instant the external Z lock releases at disembark, clipping the player
    // through the floor.
    /// A rider standing still on a transport's deck: the deck places them,
    /// and this frame's step does not move them across it (see rideHeld_).
    void setRideHeld(bool held) { rideHeld_ = held; }
    void suppressVerticalPhysics() {
        // Caught by a ship's deck on the way down from a jump on it, that is
        // its landing (0x00988490 ends the fall, MSG_MOVE_FALL_LAND), and the
        // next update says so: it stands, and its fall is still on.
        verticalVelocity = 0.0f;
        grounded = true;
        // On a transport: no fall from a placing (0x00988370, +0x44 & 0x200).
        portPlacedFall_ = false;
        // Standing on the deck: no time in the air. Counted on through a
        // ride, it read as a walk off a ledge minutes long the moment the
        // transport let go at a map change - a fall of 89 s sent with FALLING.
        airborneSeconds_ = 0.0f;
    }
    [[nodiscard]] float collisionHeight() const { return collisionHeight_; }
    /// The faces of the ground, buildings and doodads in a box, gathered as
    /// the client gathers them for the active mover (0x00783a40, flags
    /// 0x100111), or nothing where that gather fails: the box leaves the
    /// map, or reaches ground that exists but is not loaded yet (0x007a5f20,
    /// 0x007a5a60). Used by the growth fit (collision_fit.hpp).
    [[nodiscard]] std::optional<std::vector<collision::Facet>> gatherWorldFacets(const glm::vec3& lo,
                                                                                const glm::vec3& hi);
    [[nodiscard]] bool isMovingForward() const { return moveForwardActive; }
    [[nodiscard]] bool isMovingBackward() const { return moveBackwardActive; }
    [[nodiscard]] bool isStrafingLeft() const { return strafeLeftActive; }
    [[nodiscard]] bool isStrafingRight() const { return strafeRightActive; }
    [[nodiscard]] bool isTurningLeft() const { return turningLeftActive; }
    [[nodiscard]] bool isTurningRight() const { return turningRightActive; }
    [[nodiscard]] bool isAutoRunning() const { return autoRunning; }
    /// The ToggleAutoRun / TurnLeftStart / TurnRightStart bindings, which act
    /// as the key they are bound to does.
    void toggleAutoRun() { autoRunning = !autoRunning; }
    void setBindingTurnLeft(bool held) { bindingTurnLeft_ = held; }
    void setBindingTurnRight(bool held) { bindingTurnRight_ = held; }
    void pressBindingJump() { bindingJump_ = true; }
    /// The other movement bindings' held controls, by the client's input
    /// control bits (0x005fa170 sets one, 0x005fa450 clears it): 0x10 forward,
    /// 0x20 back, 0x40 / 0x80 strafe left / right, 0x2000 ascend, 0x4000
    /// descend, 0x400 / 0x800 pitch up / down. Each holds what its key does
    /// here. 0x1 and 0x2 are the mouse's own: 0x1 the right button's
    /// mouselook (MouselookStart, 0x005fcc10) and 0x2 the left button's
    /// (MoveAndSteerStart sets both, 0x005fc780), so a binding and the button
    /// hold and release the same thing.
    static constexpr uint32_t kControlMouselook = 0x1, kControlLeftMouse = 0x2,
        kControlForward = 0x10, kControlBackward = 0x20,
        kControlStrafeLeft = 0x40, kControlStrafeRight = 0x80,
        kControlPitchUp = 0x400, kControlPitchDown = 0x800,
        kControlAscend = 0x2000, kControlDescend = 0x4000;
    void setBindingControl(uint32_t bit, bool held);
    /// SitStandOrDescendStart's sit or stand, as a press of X (0x0051b1d0).
    void pressBindingSitStand() { bindingSitStand_ = true; }
    /// IsMouselooking() (0x005f9dd0): input control 0x2000001 held.
    [[nodiscard]] bool isMouselooking() const { return rightMouseDown; }
    [[nodiscard]] bool isRightMouseHeld() const { return rightMouseDown; }
    [[nodiscard]] bool isSitting() const { return sitting; }
    [[nodiscard]] bool isSwimming() const { return swimming; }
    [[nodiscard]] bool isInsideWMO() const { return cachedInsideWMO; }
    [[nodiscard]] bool isInsideInteriorWMO() const { return cachedInsideInteriorWMO; }
    void setGrounded(bool g) { grounded = g; }
    void setSitting(bool s) { sitting = s; }
    /// What the server says the character is doing: standing, sitting, seated
    /// in a chair, asleep, kneeling. UnitStandStateType.
    ///
    /// Sitting in something is a position this client does not compute - the
    /// server put the character in the chair - so grounding stands down for it.
    ///
    /// Both flags, from the one number: 1-6 is sitting or asleep and 8 is
    /// kneeling, all of which movement cancels, and 2 and 4-6 are the seats a
    /// chair puts a character in.
    void applyServerStandState(uint8_t standState) {
        sitting = (standState >= 1 && standState <= 6) || standState == 8;
        seatedInChair_ = standState == 2 || (standState >= 4 && standState <= 6);
    }
    [[nodiscard]] bool isSeatedInChair() const { return seatedInChair_; }

    /// Look the character in the face, close in, for the barber shop.
    ///
    /// The barber's preview is the character themselves - the interface asks
    /// for no camera at all, because on the real client this is the client's
    /// job. Without it the camera stays where it was, behind the character or
    /// pointed at a wall, and cycling styles changes something nobody can see:
    /// reported, twice, as there being no preview.
    ///
    /// The player's own view is put back when the chair is left.
    ///
    /// The view is the client's camera view 7 as 0x00603900(dist, pi, 0)
    /// sets it: `distance` away, level, from the front.
    void setBarberShopView(bool on, float distance = 2.4f);
    [[nodiscard]] bool isBarberShopView() const { return barberView_; }
    /// Sits where X would: one of five idle minutes (0x0052af40).
    void sitDown() { sitDownAsked_ = true; }
    [[nodiscard]] bool isOnTaxi() const { return externalFollow_; }
    [[nodiscard]] const glm::vec3* getFollowTarget() const { return followTarget; }
    /// The followed unit stands over ground that has not streamed in, so it is
    /// held where it is (the movement the client suspends, 0x00711ab0).
    [[nodiscard]] bool followTargetOverUnstreamedGround() const {
        return followTarget && groundNotStreamedYet(followTarget->x, followTarget->y);
    }
    /// Whether a game object not loaded yet may have something in a box (the
    /// last: a model's as well as a building's), asked for where the followed
    /// unit is (core/ground_coming.hpp): it is held while one may.
    void setObjectComing(std::function<bool(const glm::vec3& lo, const glm::vec3& hi, bool models)> query) {
        objectComing_ = std::move(query);
    }
    [[nodiscard]] bool heldForObject() const { return objectHeld_; }
    /// The character's eyes for a view that is not this rig's - a headset's:
    /// where it stands, raised by the pivot height and a mount's offset, and
    /// nothing else. None of the third-person camera's terrain lift, wall
    /// sweep or zoom, which move with the pitch: a head tilted down must not
    /// lower the eyes. Nothing when no character is followed.
    [[nodiscard]] std::optional<glm::vec3> eyePoint() const;
    glm::vec3* getFollowTargetMutable() { return followTarget; }

    // Movement callback for sending opcodes to server
    using MovementCallback = std::function<void(uint32_t opcode)>;
    void setMovementCallback(MovementCallback cb) { movementCallback = std::move(cb); }
    /// The mover's movement state, which the step's swims and falls are told
    /// to (mover_report.hpp).
    struct MoverStateHooks {
        std::function<bool()> falling;   ///< FALLING is set
        std::function<bool()> swimming;  ///< SWIMMING is set
        /// The ground gone without a jump, this long ago.
        std::function<void(uint32_t sinceMs)> fallBegan;
        std::function<void()> fallsFar;  ///< 0x2000 (isFallingFar)
        std::function<void()> fallOver;  ///< FallChange::Over
        /// The jump key on the ground or in the air, with the liquid this far
        /// over the feet: whether it jumps (0x0072eb80).
        std::function<bool(float liquidOverFeet)> jumpPressed;
        /// The part of its turn and pitch rates the mover's keys turn it at.
        std::function<float()> turnShare, pitchShare;
        /// The mover may always pitch (movement flags2 0x20), as a vehicle
        /// that aims does (0x005fa170's second test).
        std::function<bool()> alwaysPitches;
        /// A pitch key held or let go on such a mover off the water and the
        /// air: the same bits the aim keys hold (0x005fb1a0 -> 0x0072e900 /
        /// 0x0072e9b0, MovementHandler::setAimKey).
        std::function<void(bool up, bool held)> aimKey;
    };
    void setMoverStateHooks(MoverStateHooks hooks) { moverState_ = std::move(hooks); }
    /// The frame's real length, which the next update goes by: the delta it is
    /// given is cut at a tenth of a second.
    void setFrameSeconds(float seconds) { frameSeconds_ = seconds; }
    /// How far the fall that landed last dropped from its highest point
    /// (0x00986fb0), in yards.
    [[nodiscard]] float lastFallDrop() const { return lastFallDrop_; }

    // Callback invoked when the player stands up via local input (space/X/movement key
    // while server-sitting), so the caller can send CMSG_STAND_STATE_CHANGE(0).
    using StandUpCallback = std::function<void()>;
    void setStandUpCallback(StandUpCallback cb) { standUpCallback_ = std::move(cb); }

    /// Whether the STICKYCAMERA modified click is held: asked as the left
    /// button lets go of the camera (CameraOrSelectOrMoveStop's argument,
    /// IsModifiedClick("STICKYCAMERA"), 0x005fc730).
    void setStickyCameraProbe(std::function<bool()> probe) { stickyCameraProbe_ = std::move(probe); }
    /// Whether the follow smoothing may run for the view the camera is on:
    /// not for a view saved away from its default, unless
    /// cameraCustomViewSmoothing (0x005fff40 -> 0x005ff8e0).
    void setViewAllowsFollowSmoothing(bool allowed) { viewAllowsFollowSmoothing_ = allowed; }

    // Callback invoked when the player sits down via local input (X key).
    using SitDownCallback = std::function<void()>;
    void setSitDownCallback(SitDownCallback cb) { sitDownCallback_ = std::move(cb); }

    // Callback invoked when auto-follow is cancelled by user movement input.

    /// Click-to-move (0x007317a0, run for the player each frame by
    /// 0x00734390): asked with the facing, the frame's time and whether the
    /// mouse steers, it answers a facing to take and whether to start or stop
    /// moving forward; not active once it is over. Its turns and steps go out
    /// as the keys' do.
    struct ClickToMoveSteer {
        bool active = false;
        std::optional<float> facingYawDeg;
        std::optional<bool> forward;
        /// 0x0071aee0: a mover going forward or back stops and lets its
        /// autorun go (input control 0x1000).
        bool stopForward = false;
        /// Its Track read as Move (a follow with autoInteract off).
        bool trackAsMove = false;
        /// A swimmer's or flyer's pitch to take (0x0072ead0), radians up.
        std::optional<float> pitchRad;
        /// One that can fly takes to the air (0x006ef230(t, 1)).
        bool takeOff = false;
    };
    /// The mover as the camera has it: its pitch, the liquid's surface over
    /// its feet where it is in one, and the depth a swimmer floats at.
    struct ClickToMoveMoverIn {
        float pitchRad = 0.0f;
        std::optional<float> liquidAbove;
        float swimDepth = 0.0f;
    };
    using ClickToMoveSteerFn = std::function<ClickToMoveSteer(float facingYawDeg, float dt, bool mouseSteering,
                                                              const ClickToMoveMoverIn& mover)>;
    /// Click-to-move is steering the mover.
    [[nodiscard]] bool isClickToMoveSteering() const { return clickToMoveActive_; }
    /// A swimmer's pitch, radians up.
    [[nodiscard]] float getSwimPitchRad() const { return glm::radians(swimPitchDeg_); }
    void setClickToMoveSteer(ClickToMoveSteerFn fn) { clickToMoveSteer_ = std::move(fn); }
    /// Told when a key starts a move of its own, which ends click-to-move
    /// (0x0072e5d0 and the other starts -> 0x007272c0).
    void setClickToMoveCancel(std::function<void()> fn) { clickToMoveCancel_ = std::move(fn); }
    /// 0x0071aee0, as 0x007272c0 ends a click-to-move with its stop: what it
    /// had going ends, and a mover going forward or back stops and lets its
    /// autorun go (0x005f95f0) - whoever ended it.
    void stopClickToMoveMover() {
        clickToMoveActive_ = false;
        clickToMoveForward_ = false;
        if (wasMovingForward || wasMovingBackward) autoRunning = false;
    }

    void setUseWoWSpeed(bool use) { useWoWSpeed = use; }
    void setRunSpeedOverride(float speed) { runSpeedOverride_ = speed; }
    void setWalkSpeedOverride(float speed) { walkSpeedOverride_ = speed; }
    /// The mover's walk mode (movement flag WALKING, set by ToggleRun).
    void setWalkMode(bool walking) { walkMode_ = walking; }
    void setSwimSpeedOverride(float speed) { swimSpeedOverride_ = speed; }
    void setSwimBackSpeedOverride(float speed) { swimBackSpeedOverride_ = speed; }
    void setFlightSpeedOverride(float speed) { flightSpeedOverride_ = speed; }
    void setFlightBackSpeedOverride(float speed) { flightBackSpeedOverride_ = speed; }
    void setRunBackSpeedOverride(float speed) { runBackSpeedOverride_ = speed; }
    // Server turn rate in rad/s (SMSG_FORCE_TURN_RATE_CHANGE); 0 = use WOW_TURN_SPEED default
    void setTurnRateOverride(float rateRadS) { turnRateOverride_ = rateRadS; }
    /// The turn rate keyboard turns go at, in radians a second (+0x834).
    [[nodiscard]] float getTurnRateRad() const {
        return (turnRateOverride_ > 0.0f && turnRateOverride_ < 20.0f && !std::isnan(turnRateOverride_))
                   ? turnRateOverride_ : glm::radians(WOW_TURN_SPEED);
    }
    /// The mouse steering the character: the right button held (both
    /// buttons running too), or a finger dragging the view (FUN_005fa6b0).
    [[nodiscard]] bool isMouseSteering() const { return rightMouseDown || steering_; }
    /// The camera's own yaw held, a mouse button looking about or steering
    /// (0x005fa170: the first of the input's 0x6000003 -> Camera FREELOOK,
    /// 0x006047e0 -> 0x00601ff0 -> 0x006019b0, +0xac): no unit's facing
    /// turns it (0x00604490) - steering, the facing is the camera's own
    /// (0x006023d0 -> 0x005fb260).
    [[nodiscard]] bool isFreeLooking() const { return leftMouseDown || rightMouseDown || steering_; }
    /// The steered vehicle's aim takes the mouse's up and down instead of the
    /// camera (game::vehicle::MouseAim::Direct, 0x00756f00 -> 0x006020b0).
    void setMousePitchesVehicle(bool on) { mousePitchesVehicle_ = on; }
    /// What the mouse did while steering since the last ask (0x005fba60):
    /// whether it moved the view, and - pitching a vehicle directly - the
    /// pitch's step it held back from the camera, down positive, radians.
    struct SteerLook {
        bool moved = false;
        float downStep = 0.0f;
    };
    SteerLook takeSteerLook() {
        const SteerLook s = steerLook_;
        steerLook_ = {};
        return s;
    }
    /// The camera's pitch in the client's sense (down positive, radians).
    [[nodiscard]] float clientPitch() const { return -glm::radians(pitch); }
    void setMovementRooted(bool rooted) { movementRooted_ = rooted; }
    [[nodiscard]] bool isMovementRooted() const { return movementRooted_; }
    /// The mover's movement flags2 0x1 and 0x2: no strafing - nor rising or
    /// sinking in water and air (0x00988b00, 0x009898e0) - and no jump
    /// (0x009883f0).
    /// The mover may not move (0x005fa060 -> 0x0074ba40): its keys start
    /// nothing - no step, turn or jump - and autorun ends (0x005fbbc0).
    void setMoverHeld(bool held) { moverHeld_ = held; }
    /// Whether the mover's keys move it at all (0x005fac90, game/mover_keys.hpp).
    void setMoverKeysMove(bool may) { moverKeysMove_ = may; }
    /// Whether its keys, and the mouse, turn it (0x005fa0d0, 0x005fa110).
    void setMoverTurns(bool byKeys, bool byMouse) {
        moverKeysTurn_ = byKeys;
        moverMouseTurns_ = byMouse;
    }
    /// The mover stopped with its keys as they are (0x0071ae10): forward and
    /// back start nothing until they come to rest (forwardBackStopHolds).
    void stopForwardBack() { forwardBackStopped_ = true; }
    void setMoverKeyRestrictions(bool noStrafe, bool noJump) {
        moverNoStrafe_ = noStrafe;
        moverNoJump_ = noJump;
    }
    // Over, each of them lets the unit fall from where it is (0x0098b710): levitating
    // (0x006eba60), walking on water (0x006ef860's case 0x28), hovering (0x006e9920).
    void setGravityDisabled(bool disabled) {
        if (gravityDisabled_ && !disabled) queuePlacedFall();
        gravityDisabled_ = disabled;
    }
    void setFeatherFallActive(bool active) { featherFallActive_ = active; }
    void setWaterWalkActive(bool active) {
        if (waterWalkActive_ && !active) queuePlacedFall();
        waterWalkActive_ = active;
    }
    /// The mover is a player's ghost (0x0075e3d0's 0x8000).
    void setMoverGhost(bool ghost) { moverGhost_ = ghost; }
    /// Permission to fly - a flying mount where flight is allowed, or .gm fly.
    /// Not the same as being in the air: see isFlightAirborne.
    void setFlyingActive(bool active);
    /// The player's collision height (+0x854), which decides the water deep
    /// enough to swim in and how deep it treads (see collisionHeight_), and
    /// how high its body is to what it moves against.
    void setCollisionHeight(float height) {
        if (height <= 0.1f || height >= 50.0f) return;
        collisionHeight_ = height;
        portMover_.height = height;
    }
    [[nodiscard]] bool isFlyingActive() const { return flyingActive_; }
    /// The collision port's body half-width (0x006e9570).
    void setPortHalfWidth(float r) {
        if (r > 0.01f && r < 25.0f) portMover_.halfWidth = r;
    }
    /// And what it steps up (+0xd0).
    void setPortStepHeight(float h) { portMover_.stepHeight = h; }
    /// In the air on it. Space takes off, and touching real ground without
    /// climbing lands - after which the mount runs, falls and jumps like any
    /// other until it takes off again. Flight physics, the flight animations
    /// and the FLYING movement flag all follow this rather than permission.
    [[nodiscard]] bool isFlightAirborne() const { return flyingActive_ && flightAirborne_; }
    /// The pitch the player is flying at, in radians: the camera's while it
    /// steers, and held when it does not. What the mount tilts to and what
    /// the server is told.
    [[nodiscard]] float getFlightPitchRad() const { return glm::radians(flightPitchDeg_); }
    [[nodiscard]] bool isAscending() const { return wasAscending_; }
    /// Swimming with the swim-up or swim-down key held (swim_pitch.hpp).
    [[nodiscard]] bool isSwimRising() const { return swimming && swimRising_; }
    [[nodiscard]] bool isSwimDiving() const { return swimming && swimDiving_; }
    [[nodiscard]] bool isDescending() const { return wasDescending_; }
    void setHoverActive(bool active) {
        if (hoverActive_ && !active) {
            queuePlacedFall();
            portHoverOver_ = true;
        }
        hoverActive_ = active;
    }
    void setMounted(bool m) { mounted_ = m; }
    void setIntoxication(float amount) { intoxication_ = std::clamp(amount, 0.0f, 1.0f); }
    void setMountHeightOffset(float offset) { mountHeightOffset_ = offset; }
    /// What the camera's height is measured by while the player rides
    /// (0x00604e00, 0x006d7720): the mount's render instance and its size
    /// (the mount display's scale, +0x990), its attachment 0 in the model
    /// if it has one, and the player's collision height on it. None while
    /// on foot.
    struct MountPivot {
        uint32_t mountInstance = 0;
        float mountScale = 1.0f;
        std::optional<float> seatZ;
        float collisionHeight = 0.0f;
    };
    void setMountPivot(const std::optional<MountPivot>& mount) { mountPivot_ = mount; }
    void setExternalFollow(bool enabled) { externalFollow_ = enabled; }
    void setExternalMoving(bool moving) { externalMoving_ = moving; }
    /// The character is carried by a server move spline other than a flight
    /// path's (fear, charm, a charge): the follow smoothing's Fear state.
    void setServerMoved(bool moved) { serverMoved_ = moved; }
    void setFacingYaw(float yaw) { facingYaw = yaw; }  // For taxi/scripted movement
    /// Face `yawDeg` with the camera behind, as a teleport leaves the player
    /// (the server's orientation): the character and the view both turn.
    void faceAfterTeleport(float yawDeg);
    void clearMovementInputs();
    /// A passenger's camera looks at where its unit is drawn on the vehicle
    /// (its matrix is the seat's, 0x0074a7f0) rather than where its own
    /// movement left it; none follows the character again.
    void setVehiclePivot(const std::optional<glm::vec3>& pivot) { vehiclePivot_ = pivot; }
    /// The model the camera's closeness fades in the player's stead: the
    /// vehicle the player sits in or drives (0x004f8660 -> 0x0074c650 /
    /// 0x00748040), with its row's fade scalars where Flags 0x80000 gives
    /// them (0x00606f90). None fades the player.
    struct CameraFadeTarget {
        uint32_t instanceId = 0;
        std::optional<glm::vec2> scalars;  ///< CameraFadeDistScalarMin / Max
        std::vector<uint32_t> riders;      ///< its passengers', faded with it (0x00737390)
    };
    void setCameraFadeTarget(const std::optional<CameraFadeTarget>& target) { cameraFadeTarget_ = target; }
    /// Where the vehicle camera's pull-in looks from (0x00759580): the
    /// vehicle's place raised by its height; none while not in a seat.
    void setVehicleCollisionOrigin(const std::optional<glm::vec3>& origin);
    /// The camera's yaw is its vehicle camera's facing and its own turn on
    /// top (0x00604490): as that facing turns, so does the camera.
    void turnWithVehicle(float degrees) {
        yaw += degrees;
        // The camera looks by its own rotation, which only the input paths
        // set: turned here alone, the zeppelin's curve moved the yaw the
        // camera is placed by but not the way it looked, and the view stayed
        // fixed in the world while the deck turned under it.
        if (camera) camera->setRotation(yaw, pitch);
    }
    /// A flight path turns the character: the camera's yaw is kept off the
    /// facing (+0x11c, with +0xac 0), so it turns along. Only a unit on a
    /// spline that is not a flight's has the camera keep its own heading
    /// (0x00606f90 calls 0x00602eb0 with 1 where a spline runs and the unit's
    /// flag 0x100000 is off; 0x006019b0 adds the facing to +0x11c).
    void faceInFlight(float yawDegrees);
    /// The unit the camera looks at has UNIT_FLAG_TAXI_FLIGHT: as it gets it
    /// (+0x2a4, the last frame's) the yaw eases to straight behind, at the
    /// yaw's smooth speed and whatever the following style (0x00606f90 ->
    /// 0x00601410(0, 0, 1)); after that it is where the player turns it.
    void setOnFlight(bool onFlight);
    /// The driver's camera turns with its vehicle camera's facing, not with
    /// the keys (0x00604490 adds +0x84): the turn keys turn the vehicle
    /// alone, and the camera follows its facing as it is chased (0x0075a1c0).
    void setYawFollowsVehicleCamera(bool follows) { yawFollowsVehicleCamera_ = follows; }
    /// A seat's zoom limits (0x0074c0e0 -> 0x00600840, 0x00600890); none
    /// lifts them (0x006008e0, 0x00600920).
    void setSeatZoomLimits(std::optional<float> minDistance, std::optional<float> maxDistance);
    /// Zoomed to a distance over a time, evenly (0x005ffb70 -> 0x005ff950,
    /// 0x005ffa60: the way over the time, whatever the zoom speed).
    void zoomOverTime(float distance, float seconds);
    [[nodiscard]] float getUserTargetDistance() const { return userTargetDistance; }
    /// How far the camera stands from its unit now (the camera's +0x118).
    [[nodiscard]] float getCurrentDistance() const { return currentDistance; }
    /// A camera view (camera +0xb8, one of eight): its distance, its pitch
    /// in degrees with up positive, and its yaw in degrees from where the
    /// character faces.
    struct ViewPose {
        float distance = 0.0f;
        float pitch = 0.0f;
        float yaw = 0.0f;
    };
    /// Where the camera is going, as SaveView keeps it (0x005fe4e0 reads the
    /// targets: +0x1e8, +0x230, +0x260), with whatever the mouse and the
    /// wheel have added to a view being eased to.
    [[nodiscard]] ViewPose currentViewPose() const;
    /// Where the camera is now, part way through an ease or not (+0x118,
    /// +0x120, +0x11c - what 0x00603330 resets each target to before it
    /// measures the way to a new view).
    [[nodiscard]] ViewPose presentViewPose() const {
        return {userTargetDistance, -pitch, std::remainder(yaw - facingYaw, 360.0f)};
    }
    /// Taken to a view (0x00603330): over `seconds` with the client's ease,
    /// every part that moves over the same time; at once with none. Yaw the
    /// short way round (0x005fd5c0). A part already within 0.001 (yards, or
    /// radians) of the view is not eased (0x005fe950, 0x005fea40,
    /// 0x005feb60), so the mouse and the wheel move it as at rest.
    /// Meanwhile the mouse adds to the ease (0x006020b0 -> 0x005ffc20,
    /// 0x005fe5f0) and the wheel moves where it ends (0x006000e0).
    void goToViewPose(const ViewPose& pose, float seconds);
    /// Whether the view has been moved by the wheel or the mouse since the
    /// last view was set (+0x98 0x40: 0x006000e0, 0x006020b0 set it,
    /// 0x00603330 clears it).
    [[nodiscard]] bool viewMovedByPlayer() const { return viewMovedByPlayer_; }
    /// FlipCameraYaw(degrees) (0x005ff2c0): the camera turned about the
    /// character by that much.
    void flipYaw(float degrees) {
        yaw += degrees;
        if (camera) camera->setRotation(yaw, pitch);
    }
    /// MoveView{In,Out,Left,Right,Up,Down}Start (0x005ff000): the view
    /// moves one way - 0 in, 1 out, 2 left, 3 right, 4 up, 5 down - from
    /// now (camera +0x164), at `speed` times `rate` a second (+0x1ac; the
    /// rate is cameraDistanceMoveSpeed in yards, cameraYawMoveSpeed or
    /// cameraPitchMoveSpeed in degrees). One already moving keeps its start.
    void startViewMove(int direction, float speed, float rate);
    /// MoveView*Stop (0x005ff0a0 ff.): one moving stops now (+0x17c); the
    /// next step moves it to here and lets it go (0x00600080).
    void stopViewMove(int direction);
    /// The camera's distance mode (0x00600590): the distance of the mode left
    /// is kept - the one remembered before a seat's zoom where there is one
    /// (0x005ff320) - and the new mode's (savedModeDistance) zoomed to over
    /// `seconds`, half a second at least, where `animate` asks and it
    /// differs. Mode 1 lets the wheel out to 50 (0x006000e0).
    void setCameraDistanceMode(int mode, float seconds, bool animate, std::optional<float> remembered);
    [[nodiscard]] int getCameraDistanceMode() const { return distanceMode_; }
    /// The vehicle's CameraYawOffset and CameraPitchOffset, eased to over
    /// `seconds` (0x0074c0e0 -> 0x005fe890, 0x005fe8d0): the yaw turns where
    /// the camera stands about what it looks at (0x00601d60 -> 0x00600730),
    /// the pitch tilts the view (0x00606f90 -> 0x004c55b0).
    void setVehicleCameraOffsets(float yawOffset, float pitchOffset, float seconds);
    /// Out of every seat and with no seat change to come, the offsets are on
    /// their way to 0 (0x005fe890, 0x005fe8d0 take them from the seat alone):
    /// ones a lost seat change left behind are eased out over half a second,
    /// rather than turning the camera on foot.
    void releaseVehicleCameraOffsets();
    void suppressMovementFor(float seconds) { movementSuppressTimer_ = jumpSuppressTimer_ = seconds; }
    /// The mover put somewhere on the same map and its movement flags gone
    /// with it (0x006ecf80 -> 0x0098ba90): as the acknowledgement goes
    /// (0x007413f0, 0xC7) the client lets its moves, strafes, turns and
    /// pitches go (0x005f95e0) and has the keys still held start them again
    /// (0x005fbbc0): MSG_MOVE_START_FORWARD after the acknowledgement.
    void restartHeldMoves() {
        wasMovingForward = wasMovingBackward = false;
        wasStrafingLeft = wasStrafingRight = false;
        wasTurningLeft = wasTurningRight = false;
        wasPitchKeys_ = 0;
    }
    void suspendGravityFor(float seconds) { gravitySuspendTimer_ = seconds; }

    /// A knockback's fall (0x006e9ff0): begun at the packet's vertical speed
    /// (negative is up), along its direction at its horizontal speed, which
    /// the fall keeps. The packet's direction is the render axes' already.
    void applyKnockBack(float vcos, float vsin, float hspeed, float vspeed);

    /// A CameraShakes row added to the camera where it happened (0x00606330):
    /// a spell kit's shake, or SMSG_CAMERA_SHAKE's at the player.
    void addCameraShake(const camera_shake::Shake& shake, const glm::vec3& origin);

    /// How much of a shake to actually apply, 0 to 1.
    ///
    /// The client moves the view on its own for spell effects and for
    /// thunderstorms, and had no control over any of it.
    /// Nothing in 2004 offered one; every game does now, because for some
    /// people it is the difference between playing and feeling ill. Zero stops
    /// it outright.
    void setShakeScale(float scale) {
        shakeScale_ = scale < 0.0f ? 0.0f : (scale > 1.0f ? 1.0f : scale);
    }
    [[nodiscard]] float shakeScale() const { return shakeScale_; }

    // For first-person player hiding
    void setCharacterRenderer(class CharacterRenderer* cr, uint32_t playerId) {
        characterRenderer = cr;
        playerInstanceId = playerId;
    }

private:
    Camera* camera;
    TerrainManager* terrainManager = nullptr;
    /// One frame's input and physics setup, handed to whichever camera mode is
    /// running.
    ///
    /// update() reads the keyboard, works out the speed and the axes, and then
    /// splits into two branches - the third-person camera that moves a character
    /// and the free-fly camera that moves itself. The branches were fifteen
    /// hundred lines and two hundred lines of one function, and this is what
    /// they both need from the part before the split.
    struct FrameInput {
        float physicsDeltaTime = 0.0f;
        float gravity = 0.0f;
        float jumpVel = 0.0f;
        float speed = 0.0f;
        glm::vec3 forward{0.0f};      ///< movement axes, flattened onto XY
        glm::vec3 right{0.0f};
        glm::vec3 forward3D{0.0f};    ///< the camera's own forward, with pitch
        /// A swimmer's forward: its facing tilted by the unit's pitch
        /// (swimPitchDeg_), not the camera's.
        glm::vec3 swimForward3D{0.0f};
        glm::vec3 flightForward{0.0f};   ///< where W flies: the facing, at the flight pitch
        glm::vec3 movement{0.0f};     ///< the horizontal move this frame; the modes adjust it
        bool nowForward = false;
        bool nowBackward = false;
        bool nowStrafeLeft = false;
        bool nowStrafeRight = false;
        bool nowTurnLeft = false;
        bool nowTurnRight = false;
        bool nowJump = false;
        bool spaceHeld = false;       ///< held, not pressed: rising in water and in flight
        bool xDown = false;
        bool noAscendDescend = false;  ///< flags2 0x1: no rising or sinking (0x009898e0)
    };

    /// The camera that orbits a character and moves it: collision, grounding,
    /// swimming, zoom, and the pullback that keeps the camera out of walls.
    void updateThirdPersonCamera(float deltaTime, FrameInput& f);

    /// The camera that flies itself, used when nothing is being followed.
    void updateFreeFlyCamera(float deltaTime, FrameInput& f);

    /// Where the followed character wants to be this frame: the movement
    /// intent and the swept wall collision. The floor is not consulted yet.
    glm::vec3 moveFollowedCharacter(float deltaTime, FrameInput& f, glm::vec3& prevTargetPos);

    /// The collision port's liquid level at the feet, found where the client
    /// looks (collision_liquid.hpp, 0x007a1bc0), or none.
    [[nodiscard]] std::optional<float> portLiquidLevelAt(const glm::vec3& feet) const;
    /// The step's move from `from` toward
    /// `wanted` made by the client's ground movement (collision_walk.hpp) or,
    /// in the air, a sweep along the fall. Answers where the feet end up.
    glm::vec3 portMove(const glm::vec3& from, const glm::vec3& wanted, float dt);
    /// The facets round a box from the ground, buildings and doodads.
    void gatherPortFacets(const glm::vec3& lo, const glm::vec3& hi, std::vector<collision::Facet>& out) const;
    /// Placed by a teleport or a world entry: the unit starts falling once
    /// the world under it is loaded (0x006ecf80 / 0x006f1520 -> 0x0098b710
    /// -> 0x00988370), landing at once where it stands on ground.
    bool portPlacedFall_ = false;
    collision::Mover portMover_;
    /// Where portMove last put the unit: what moved it since (a transport
    /// carrying it) is the difference to the next step's start. The mover's
    /// own place is set to the character's elsewhere (the swim check).
    glm::vec3 portLastOut_{0.0f};
    bool portLastOutValid_ = false;
    bool portBlocked_ = false;
    collision::StepUpTrace portStepTrace_;
    /// WOWEE_FLOOR_DEBUG only: the last swim step's mover, move and outcome,
    /// written out with the faces round it when the swim stops (T634).
    std::string portSwimStepDebug_;
    /// The unit rising (+0x44 0x400000) while it swims or flies: jump held.
    bool portAscending_ = false;
    /// The unit moving along (+0x44 & 0xf: forward, back or sideways) this
    /// frame, for the swimmer's jump out at the surface (surfaceJumpDue).
    bool portMovingAlong_ = false;
    /// The swim check found the swimmer due to jump out (surfaceJumpDue):
    /// the swim step jumps this frame.
    bool portSurfaceJump_ = false;
    /// How long the port's unit has flown, for 0x0073a890's two seconds.
    uint32_t portFlyMs_ = 0;
    /// Standing still on a transport's deck (setRideHeld). The client moves
    /// a unit only while it moves (0x00762e00 runs for flags 0x40c0100f), so
    /// nothing here shifts a rider who is not walking: the wall push-out and
    /// the floor probes against the hull did, by up to half a yard for a
    /// frame, until the deck placed them back - the rider, and the camera
    /// with them, stepping to the side and back during the flight.
    bool rideHeld_ = false;
    float lastFallDrop_ = 0.0f;
    collision::Facet portBlocking_;
    float portDebugTimer_ = 0.0f;
    // The physics started a jump from the ground this frame: the jump packet
    // goes out for it whatever the ground reads by the time the packets do.
    bool jumpStarted_ = false;

    /// Where the camera sits relative to the character it follows: pivot, zoom,
    /// the pullback that keeps it out of walls, and the first-person threshold.
    void updateOrbitCamera(float deltaTime, FrameInput& f, const glm::vec3& targetPos);

    /// Move from `from` to `to` in small steps, letting the walls push back.
    ///
    /// A single long move tunnels through thin geometry, so it is broken into
    /// steps of 20cm inside a building and 35cm outside, capped at eight. An
    /// upward Z correction is kept - that is a ramp - and a downward one is
    /// dropped, because a wall must never pull the character into the floor.
    ///
    /// Written out three times, for walking, for swimming, and for the free-fly
    /// camera, with the step sizes and the cap repeated in each.
    /// `includeDoodads` adds M2 collision, which the free-fly camera does not use.
    glm::vec3 sweepAgainstWalls(const glm::vec3& from, const glm::vec3& to, bool includeDoodads);

    WMORenderer* wmoRenderer = nullptr;
    M2Renderer* m2Renderer = nullptr;
    WaterRenderer* waterRenderer = nullptr;
    CharacterRenderer* characterRenderer = nullptr;
    uint32_t playerInstanceId = 0;

    // Stored rotation (avoids lossy forward-vector round-trip)
    float yaw = 180.0f;
    float pitch = -30.0f;
    float facingYaw = 180.0f;  // Character-facing yaw (can differ from camera yaw)
    float travelYaw_ = 180.0f; // Heading of actual movement vector (see getTravelYaw)

    // Movement settings
    float movementSpeed = 50.0f;
    float sprintMultiplier = 3.0f;
    float slowMultiplier = 0.3f;

    // Mouse settings
    // The base of each axis, before the picture's ratio (see
    // getMouseSensitivity above). 0.225 is Mouse Look Speed's registered 180
    // degrees times the 0.00125 the client turns per movement of the mouse
    // (0x006020b0). 0.15 is where the look slider's pitch lands at that same
    // default: half its 180, times 1/600.
    float mouseSensitivity = 0.225f;
    float mousePitchSensitivity = 0.15f;
    bool invertMouse = false;
    bool invertYaw = false;
    bool mouseButtonDown = false;
    bool leftMouseDown = false;
    bool rightMouseDown = false;
    bool mousePitchesVehicle_ = false;
    SteerLook steerLook_;
    /// Takes or gives back the cursor as the buttons' controls are held.
    void updateMouseCapture();
    // Camera rotation only begins once the mouse moves past a small dead-zone while a
    // button is held. This keeps a click (to select an NPC) from nudging the view on
    // tiny hand jitter - which made NPCs appear to shift out from under the cursor.
    bool rotateArmed_ = false;
    /// Where the cursor has got to since the press, as a net offset.
    ///
    /// Summed signed rather than as |dx|+|dy| per event: the old measure was
    /// the length of the path the cursor took, so a trackpad click that
    /// jittered a few pixels and came back to where it started still read as
    /// a drag and swung the view. What decides a click elsewhere is the
    /// straight line from press to release, and this is now the same line.
    float dragOffsetX_ = 0.0f;
    float dragOffsetY_ = 0.0f;

    // Third-person orbit camera (WoW-style)
    bool thirdPerson = false;
    float userTargetDistance = 10.0f;   // What the player wants (scroll wheel)
    float currentDistance = 10.0f;      // Smoothed actual distance
    float collisionDistance = 10.0f;    // Max allowed by collision
    bool externalFollow_ = false;
    bool onFlight_ = false;  ///< setOnFlight
    std::optional<glm::vec3> vehiclePivot_;
    std::optional<CameraFadeTarget> cameraFadeTarget_;
    std::optional<glm::vec3> vehicleCollisionOrigin_;
    game::vehicle::CameraPullIn vehiclePullIn_;
    /// The vehicle camera's point - its seat's CameraOffset about the unit -
    /// pulled in toward its vehicle where the world is in the way
    /// (0x00759580: from +0x2c to +0x38).
    [[nodiscard]] glm::vec3 vehiclePulledIn(const glm::vec3& point, float deltaTime);
    uint32_t cameraFadedInstance_ = 0;  ///< the model faded last frame
    std::vector<uint32_t> cameraFadedRiders_;  ///< and its passengers'
    /// The camera's closeness fades its unit's model (0x00606f90).
    void applyCameraFade(const glm::vec3& cameraPos, float distance, float pivotHeight);
    std::optional<float> seatZoomMin_;
    std::optional<float> seatZoomMax_;
    float timedZoomFrom_ = 0.0f;
    float timedZoomTo_ = 0.0f;
    float timedZoomSeconds_ = 0.0f;
    float timedZoomElapsed_ = -1.0f;  ///< below 0: none running
    int distanceMode_ = 0;                  ///< +0x2c4
    float savedDistance_ = -1.0f;           ///< cameraSavedDistance; below 0 until the first change
    float savedVehicleDistance_ = -1.0f;    ///< cameraSavedVehicleDistance, "-1.0"
    /// A view being eased to (0x00603330 with style 1): each part that moves
    /// from where it was, the yaw from the facing and applied as it changes,
    /// so a turn made meanwhile - by the mouse or the character - is kept.
    game::vehicle::EasedCameraOffset viewDistance_;
    game::vehicle::EasedCameraOffset viewPitch_;
    game::vehicle::EasedCameraOffset viewYaw_;
    float viewYawApplied_ = 0.0f;
    bool viewBlending_ = false;
    /// The controls the follow smoothing last saw: move, strafe, turn keys,
    /// left button, right button (bits 0-4).
    uint32_t followSmoothControls_ = 0;
    /// The camera let go sticky (+0x98 0x20, 0x00604850): no follow smoothing
    /// until a button lets go of it plainly.
    bool stickyCamera_ = false;
    std::function<bool()> stickyCameraProbe_;
    bool viewAllowsFollowSmoothing_ = true;
    /// The button whose release last let go of the camera was the left one.
    bool releasedByLeft_ = false;
    /// Start (or stop) the follow smoothing for the controls' state.
    /// `trackOrFear`: click-to-move's Track or a spline's Fear among the
    /// controls, which picks cameraSmoothTrackingStyle (0x00602760).
    void startFollowSmoothing(camera_smooth::State state, bool pitchFree, bool trackOrFear = false);
public:
    /// cameraSmoothStyle and cameraSmoothTrackingStyle, as the CVars stand.
    void setSmoothStyles(int smoothStyle, int trackingStyle) {
        smoothStyle_ = smoothStyle;
        smoothTrackingStyle_ = trackingStyle;
    }
    /// cameraWaterCollision: the liquids' surfaces are in the camera's way (0x005fec50).
    void setWaterCollision(bool on) { waterCollision_ = on; }
    /// cameraPivot, cameraPivotDXMax and cameraPivotDYMin (smart_pivot.hpp).
    void setSmartPivot(bool on, float yawMost, float pitchLeast) {
        pivotStanding_.on = on;
        pivotLimits_.yawMost = yawMost;
        pivotLimits_.pitchLeast = pitchLeast;
    }
private:
    bool waterCollision_ = true;
    smart_pivot::Pivot smartPivot_;
    smart_pivot::Standing pivotStanding_;
    /// For WOWEE_CAMCOL_DIAG: what the last frame's swept box took - the
    /// line's distance before it, the largest reach (negative: none), and
    /// the triangle that gave it (0 building, 1 doodad, 2 liquid).
    struct BoxDiag {
        float lineDistance = 0.0f;
        float reached = -1.0f;
        int kind = 0;
        std::array<glm::vec3, 3> tri{};
    };
    BoxDiag boxDiag_;
    smart_pivot::Limits pivotLimits_;
    bool viewTilted_ = false;   ///< the camera's rotation has the tilt in it
    /// The mouse's turn (0x006020b0), by its own way: the pitch, or the tilt.
    void mouseLook(float yawDegrees, float pitchDownDegrees, float sign);
    /// What the tilt adds to the pitch of the view, degrees up.
    [[nodiscard]] float tiltUpDegrees() const { return -glm::degrees(smartPivot_.tilt()); }
    int smoothStyle_ = camera_smooth::kDefaultStyle;
    int smoothTrackingStyle_ = camera_smooth::kDefaultStyle;
    /// The Fear state's ease, planned for a character carried by a server
    /// spline: afresh whenever the way it faces changes.
    void followServerSpline();
    bool viewMovedByPlayer_ = false;
    /// The six view movements (+0x160: two bits each, started and stopped).
    struct ViewMove {
        bool started = false;
        bool stopped = false;
        uint32_t from = 0;   ///< +0x164: moved up to
        uint32_t until = 0;  ///< +0x17c: stopped at
        uint32_t ends = 0;   ///< +0x194: a timed one's end, 0 for none
        float speed = 1.0f;  ///< +0x1ac
        float rate = 0.0f;
    };
    std::array<ViewMove, 6> viewMoves_{};
    /// 0x00600080's walk of them: each moved by the time since it last was,
    /// to its stop where it has one.
    void stepViewMoves();
    /// The wheel's limits on the distance, as zoomBy holds it.
    [[nodiscard]] float clampedZoomDistance(float distance) const;
    /// The mouse's turn of the camera (0x006020b0): yaw and pitch in degrees.
    void lookBy(float yawDegrees, float pitchDegrees);
    game::vehicle::EasedCameraOffset vehicleYawOffset_;
    game::vehicle::EasedCameraOffset vehiclePitchOffset_;
    uint32_t cameraClockMs_ = 0;
    static constexpr float MIN_DISTANCE = 0.5f;     // Minimum zoom (first-person threshold)
    static constexpr float MAX_DISTANCE_NORMAL = 15.0f;   // cameraDistanceMax's default
    static constexpr float MAX_DISTANCE_EXTENDED = 50.0f;  // Extended max zoom out
public:
    /// The largest multiple worth offering: the camera as far back as this
    /// client has ever allowed. Declared here because it is built from the two
    /// constants above. See setMaxDistanceFactor.
    static constexpr float kMaxDistanceFactorLimit =
        MAX_DISTANCE_EXTENDED / MAX_DISTANCE_NORMAL;
private:
    bool extendedZoom_ = false;
    static constexpr float ZOOM_SMOOTH_SPEED = 15.0f;  // How fast zoom eases
public:
    void setPivotHeight(float h) { pivotHeight_ = std::clamp(h, 0.0f, 3.0f); }
    [[nodiscard]] float getPivotHeight() const { return pivotHeight_; }

    /// The console's `pitchLimit` (0x005fe400): how far the view may be tilted,
    /// in degrees from straight out. Written the way the command writes it - the
    /// same number on both sides, so `/pitchlimit -45` leaves a maximum below its
    /// minimum and no pitch inside the range. The client keeps the pair in
    /// radians; every pitch clamp here works in degrees, so the pair is held
    /// degrees and the conversion is this setter's.
    void setPitchLimitDegrees(float degrees) {
        pitchLimitMaxDeg_ = degrees;
        pitchLimitMinDeg_ = -degrees;
    }

    /// Where the camera looks, on the character it is following.
    ///
    /// pivotHeight_ is a distance in metres, and a metre is a different part
    /// of a gnome than it is of a tauren: at a fixed 1.6 the camera orbited a
    /// point above a short character's head and zoomed into thin air.
    ///
    /// Scaling it by total height was not enough. Measured against the head
    /// bone afterwards, it put the pivot between 81% and 92% of the way up to
    /// the head for every race in the game - and at 126% for a gnome female
    /// and 132% for a gnome male, a quarter of a metre above the bone, on a
    /// character 1.3 tall. A gnome's head and hair are 40% of its height
    /// where everyone else's are 15%, so its box says nothing about where its
    /// face is. The setting is read as a proportion of the head bone it was
    /// chosen against and applied to the head bone of whoever is being
    /// followed. Height stays as the fallback, for a skeleton with no head
    /// bone in it.
    ///
    /// Static and given the setting, so the arithmetic can be checked against
    /// the measured models without standing a camera up.
    [[nodiscard]] static float pivotHeightFor(float setting, float characterHeight,
                                              float headBoneZ) {
        if (headBoneZ > 0.01f) {
            return std::clamp(headBoneZ * (setting / kPivotReferenceHeadZ), 0.2f, 3.0f);
        }
        if (characterHeight <= 0.01f) return setting;
        return std::clamp(characterHeight * (setting / kPivotReferenceHeight), 0.2f, 3.0f);
    }

    /// How far the pivot has to rise for the camera to clear the ground.
    ///
    /// The camera sits behind the character along the look direction, so on a
    /// slope it can end up inside the hill; raising the pivot raises it with
    /// it. All four arguments are in world Z except the direction, which is
    /// the vertical part of the unit vector from pivot to camera.
    ///
    /// Measured at the camera rather than at the pivot, and against a small
    /// clearance rather than a fixed height above the terrain. The rule was
    /// "keep the pivot two metres above the ground under the camera", which
    /// is an absolute height and therefore undoes any attempt to put the
    /// pivot on the character by exactly the amount that attempt moved it: on
    /// flat ground a gnome's 0.65 was lifted by 1.35 and a human's 1.60 by
    /// 0.40, and both ended up at 2.00 above the feet. It made no difference
    /// which character was being followed, which is what made three separate
    /// fixes to the pivot itself change nothing on screen.
    ///
    /// Static and given everything it uses, so the rule can be checked
    /// against a gnome on flat ground without standing a world up.
    [[nodiscard]] static float terrainPivotLift(float pivotZ, float camDirZ, float distance,
                                                float terrainZAtCamera) {
        constexpr float kMinCamClearance = 0.6f;
        constexpr float kMaxLift = 1.4f;
        const float camZ = pivotZ + camDirZ * distance;
        const float clearance = camZ - terrainZAtCamera;
        if (clearance >= kMinCamClearance) return 0.0f;
        return std::clamp(kMinCamClearance - clearance, 0.0f, kMaxLift);
    }

    /// The pivot for whoever is being followed right now.
    ///
    /// Measured on the model as the client measures it (camera_pivot.hpp,
    /// 0x00604e00): its Breath attachment, held between 0.8333 and the
    /// followed unit's collision height less 1/6. The setting scales that
    /// against its default, so the default is the client's own pivot. The
    /// barber shop's close view, and a model not measured yet, keep the
    /// head-bone rule above.
    ///
    /// On the player's mount the rider's Mount pose lowers it and the seat
    /// lifts it, under the mounted collision height; swimming, the Swim
    /// pose lowers it (0x00604e00 -> 0x00604640).
    [[nodiscard]] float followedPivotHeight() const {
        if (barberView_ || followedModelPivot_ <= 0.0f)
            return pivotHeightFor(pivotHeight_, followedHeight_, followedHeadZ_) +
                   (mounted_ && !followingOtherUnit() ? mountHeightOffset_ : 0.0f);
        return camera_pivot::selectHeight(followedTargetHeights(), swimming && !followingOtherUnit());
    }
    /// 0x00604e00's heights for whoever is followed.
    [[nodiscard]] camera_pivot::TargetHeights followedTargetHeights() const {
        const bool riding = followingMount();
        const float height = riding && mountPivot_->collisionHeight > 0.0f ? mountPivot_->collisionHeight
                                                                            : followedCollisionHeight();
        return camera_pivot::targetHeights(followedModelPivot_ * (pivotHeight_ / PIVOT_HEIGHT_DEFAULT), riding,
                                           followedMountPoseDrop_, followedSwimPoseDrop_,
                                           riding ? followedSeatLift_ : 0.0f,
                                           camera_pivot::pivotCeiling(height, !followingOtherUnit()));
    }
    /// Whether the camera follows the player on its mount.
    [[nodiscard]] bool followingMount() const {
        return mounted_ && mountPivot_.has_value() && !followingOtherUnit();
    }
    /// The pivot's height this frame: the target eased to (0x00603230 ->
    /// 0x006010e0) and drawn down by what is over the unit (0x00605d60).
    [[nodiscard]] float currentPivotHeight() const {
        return pivotEase_.placed ? pivotCollided_ : followedPivotHeight();
    }
    /// The unit the camera follows in the player's stead - a possessed unit
    /// the client moves (the camera's +0x88 is the farsight object): its
    /// render instance, and that it is no player. 0 follows the player.
    void setFollowedUnitInstance(uint32_t instanceId) { followedUnitInstance_ = instanceId; }
    [[nodiscard]] uint32_t followedInstance() const {
        return followedUnitInstance_ != 0 ? followedUnitInstance_ : playerInstanceId;
    }
    [[nodiscard]] bool followingOtherUnit() const { return followedUnitInstance_ != 0; }
private:
    static constexpr float PIVOT_HEIGHT_DEFAULT = 1.6f;
    /// The height PIVOT_HEIGHT_DEFAULT was chosen against, so the default puts
    /// the pivot exactly where it always did for a character of that size and
    /// only moves it for the ones it was wrong for.
    ///
    /// Measured off the models rather than guessed: a human male stands 2.13
    /// in bind pose, a night elf 2.29, a tauren 2.33, a gnome 1.17. Guessed at
    /// two metres this put every pivot at 80% of height - which lowered a
    /// gnome's, the point of the change, but quietly raised a night elf's from
    /// 1.60 to 1.83. Against the real figure the tall races keep what they had.
    static constexpr float kPivotReferenceHeight = 2.13f;
    /// Where the head bone sits on the character the default was chosen
    /// against - a human male's is at 1.843 - so that camera stays exactly
    /// where it was and only the ones the metre was wrong for move. Against
    /// it a night elf female goes 1.72 -> 1.77, a tauren male 1.75 -> 1.64,
    /// and a gnome male 1.00 -> 0.65.
    static constexpr float kPivotReferenceHeadZ = 1.843f;
    float pivotHeight_ = PIVOT_HEIGHT_DEFAULT;  // User-configurable pivot height
    /// The followed character's height, refreshed as it is followed. Zero
    /// until something has been measured, which reads as the old behaviour.
    float followedHeight_ = 0.0f;
    /// The followed character's head bone in model Z, zero until measured or
    /// if its skeleton names no head.
    float followedHeadZ_ = 0.0f;
    /// The followed model's own pivot (camera_pivot::modelPivot), zero until
    /// measured.
    float followedModelPivot_ = 0.0f;
    /// The followed model's Mount (91) and Swim (42) poses' drops below its
    /// Stand top (camera_pivot::poseDrop), and the mount's seat lift.
    float followedMountPoseDrop_ = 0.0f;
    float followedSwimPoseDrop_ = 0.0f;
    float followedSeatLift_ = 0.0f;
    std::optional<MountPivot> mountPivot_;
    /// The pivot's height, eased to its target (+0x128), and as the frame's
    /// collision over the unit leaves it.
    camera_pivot::Ease pivotEase_;
    float pivotCollided_ = 0.0f;
    /// The camera's distance after a collision drew it in (+0x118), easing
    /// back out to the zoom over two seconds.
    camera_pivot::Ease pullInEase_;
    /// Measures the followed model's poses for the heights above.
    void measureFollowedPoses();
    /// 0x00605d60's line straight up over the feet: the eased height drawn
    /// down by whatever is over the unit.
    float collideFollowedPivot(const glm::vec3& feet, float deltaTime);
    /// A possessed unit's render instance the camera follows; 0 the player.
    uint32_t followedUnitInstance_ = 0;
    /// The collision height the pivot is held below: the player's (+0x854),
    /// or 73/36 for another unit followed (a creature's is, unless its
    /// model sizes it).
    [[nodiscard]] float followedCollisionHeight() const {
        return followingOtherUnit() ? camera_pivot::kUnitCeilingHeight : collisionHeight_;
    }
    /// Whether the terrain is currently raising the pivot, so that starting
    /// and stopping is said once each rather than every frame.
    bool pivotLiftActive_ = false;
    static constexpr float CAM_SPHERE_RADIUS = 0.32f;  // Keep camera farther from geometry to avoid clipping-through surfaces
    static constexpr float COLLISION_FOCUS_RADIUS_THIRD_PERSON = 20.0f;  // Reduced for performance
    static constexpr float COLLISION_FOCUS_RADIUS_FREE_FLY = 20.0f;
    /// How far the view may be tilted up and down, in degrees - the client's
    /// pair at 0x00ad1b4c (max) and 0x00ad1b50 (min), held there in radians and
    /// initialised to ±0x3fc6d3f2/0xbfffd3f2, which is ±89°. A pair rather than
    /// two constants because the console's `pitchLimit` command (0x005fe400)
    /// writes both: +deg into the max, -deg into the min, nothing bounded and
    /// the sign not taken apart - so a negative argument asks for a range that
    /// holds no pitch at all, which is what the original asks for as well.
    float pitchLimitMinDeg_ = -89.0f;
    float pitchLimitMaxDeg_ = 89.0f;
    glm::vec3* followTarget = nullptr;
    float smoothedCollisionDist_ = -1.0f;           // Asymmetrically-smoothed WMO collision limit (-1 = uninitialised)
    /// The ground's own limit, smoothed before it is combined with the built
    /// geometry's. A hillside's marched height moves a little with every step
    /// the player takes, and passing that straight through is a shudder.
    float smoothedTerrainDist_ = -1.0f;
    /// How far the camera is currently being lifted clear of, or dropped
    /// below, the water surface. Eased both ways so crossing the water's
    /// edge does not jump the view.
    float waterNudgeZ_ = 0.0f;
    /// Where the followed unit's eyes are in the water (0x006049c0), for what the
    /// camera stays on the same side of and the pitch it takes as they cross.
    camera_pivot::Water followedWater_ = camera_pivot::Water::None;
    /// The liquids' surfaces within a box, three points a triangle.
    void gatherWaterTriangles(const glm::vec3& lo, const glm::vec3& hi, std::vector<glm::vec3>& out) const;

    // Gravity / grounding
    float verticalVelocity = 0.0f;
    bool grounded = false;
    // A jump commits to the direction and speed it left the ground with, as in
    // the retail client: letting go of the keys mid-air does not stop you.
    bool jumpLocked_ = false;
    glm::vec3 jumpMoveDir_{0.0f};
    float jumpMoveSpeed_ = 0.0f;
    float locomotionSpeed_ = 0.0f;  // see getLocomotionSpeed
    static constexpr float STAND_EYE_HEIGHT = 1.2f;  // Standing eye height
    static constexpr float CROUCH_EYE_HEIGHT = 0.6f; // Crouching eye height
    float eyeHeight = STAND_EYE_HEIGHT;
    float lastGroundZ = 0.0f;  // Last known ground height (fallback when no terrain)
    static constexpr float GRAVITY = -30.0f;
    static constexpr float JUMP_VELOCITY = 15.0f;
    /// A jump starts where the mover may jump (0x009883f0): on the press, on
    /// ground - falling, it starts none - and not rooted.
    bool takeJump(FrameInput& f);

    // Cached isInsideWMO result (throttled to avoid per-frame cost)
    bool cachedInsideWMO = false;
    bool cachedInsideInteriorWMO = false;
    /// How much of the zoom the collision sweep has taken, and how long
    /// nothing has been in the way. See the pull in updateOrbitCamera.
    float collisionZoomDebt_ = 0.0f;
    float collisionClearSeconds_ = 0.0f;
    int insideStateCheckCounter_ = 0;
    glm::vec3 lastInsideStateCheckPos_ = glm::vec3(0.0f);
    int insideWMOCheckCounter = 0;
    glm::vec3 lastInsideWMOCheckPos = glm::vec3(0.0f);

    // Cached camera WMO floor query (skip if camera moved < 0.3 units)
    glm::vec3 lastCamFloorQueryPos = glm::vec3(0.0f);
    std::optional<float> cachedCamWmoFloor;
    bool hasCachedCamFloor = false;

    // Terrain-aware camera pivot lift cache (throttled for performance).
    glm::vec3 lastPivotLiftQueryPos_ = glm::vec3(0.0f);
    float lastPivotLiftDistance_ = 0.0f;
    int pivotLiftQueryCounter_ = 0;
    float cachedPivotLift_ = 0.0f;
    static constexpr int PIVOT_LIFT_QUERY_INTERVAL = 3;
    static constexpr float PIVOT_LIFT_POS_THRESHOLD = 0.5f;
    static constexpr float PIVOT_LIFT_DIST_THRESHOLD = 0.5f;



    // Ray-march the terrain heightfield along pivot→camDir and return the
    // farthest camera distance that keeps clearance above the terrain surface.
    // Returns maxDist when the ray stays clear (or terrain is unavailable).
    [[nodiscard]] float raymarchTerrainCameraLimit(const glm::vec3& pivot, const glm::vec3& camDir,
                                     float maxDist) const;

    // The terrain a camera at (x, y) must stay above, or nothing when the
    // character is under the heightfield (a cave, a tunnel) and the terrain
    // over them is a roof rather than a floor.
    [[nodiscard]] std::optional<float> cameraTerrainFloor(float x, float y,
                                                          const glm::vec3& targetPos) const;

    // Swimming
    bool swimming = false;
    bool wasSwimming = false;
    /// The swim jump's MSG_MOVE_JUMP, sent with this frame's messages.
    bool swimJumpPending_ = false;
    static constexpr float SWIM_SPEED_FACTOR = 0.67f;
    static constexpr float SWIM_GRAVITY = -5.0f;
    static constexpr float SWIM_BUOYANCY = 8.0f;
    static constexpr float SWIM_SINK_SPEED = -3.0f;
    // The player's collision height (CreatureModelData CollisionHeight at its
    // scale, unit +0x854; setCollisionHeight), which swimming is measured by
    // (0x00730d10): a unit starts to swim where the water over its feet is
    // deeper than three quarters of it, stops where it is a thirty-sixth of
    // a yard less, and treads with its feet that far under the surface
    // (0x0072f1f0 holds it at exactly 0.75 of the height). 73/36 until told,
    // a human's or an elf's 2.03 - which floats the feet 1.52 down, the
    // water at the chest.
    float collisionHeight_ = 73.0f / 36.0f;
    [[nodiscard]] float swimFloatDepth() const { return 0.75f * collisionHeight_; }
    [[nodiscard]] float swimExitDepth() const { return swimFloatDepth() - 1.0f / 36.0f; }

    // Movement input suppression (after teleport/portal, ignore held keys)
    float movementSuppressTimer_ = 0.0f;
    float jumpSuppressTimer_ = 0.0f;
    // Gravity suspension (after world entry, hold Z until ground detected)
    float gravitySuspendTimer_ = 0.0f;

    // State
    bool enabled = true;
    bool sitting = false;
    /// Seated in something rather than on the ground: a chair, a bench, the
    /// barber's chair. Held apart from `sitting` because only this one means
    /// the character's height is the server's to decide.
    bool seatedInChair_ = false;
    bool barberView_ = false;
    float savedBarberYaw_ = 0.0f;
    float savedBarberPitch_ = 0.0f;
    float savedBarberDistance_ = 10.0f;
    float savedBarberPivot_ = 0.0f;
    float maxDistanceFactor_ = 1.0f;
    float distanceMax_ = MAX_DISTANCE_NORMAL;
    bool xKeyWasDown = false;
    bool autoRunning = false;
    bool bindingTurnLeft_ = false;
    bool bindingTurnRight_ = false;
    bool bindingJump_ = false;
    uint32_t bindingControls_ = 0;
    bool bindingSitStand_ = false;
    bool tildeWasDown = false;

    // Click-to-move: the steer, its cancel, and what it has the mover doing.
    ClickToMoveSteerFn clickToMoveSteer_;
    std::function<void()> clickToMoveCancel_;
    bool clickToMoveActive_ = false;
    bool clickToMoveForward_ = false;
    bool clickToMoveKeysHeld_ = false;
    bool clickToMoveTrackAsMove_ = false;

    // Movement state tracking (for sending opcodes on state change)
    bool wasMovingForward = false;
    bool wasMovingBackward = false;
    bool wasStrafingLeft = false;
    bool wasStrafingRight = false;
    bool wasTurningLeft = false;
    bool wasTurningRight = false;
    /// How long the player has been off the ground.
    float airborneSeconds_ = 0.0f;
    /// How many physics steps this frame is split into (updateThirdPersonCamera):
    /// the client moves a unit by the whole frame at once, and keeps it to the
    /// ground by that whole move (collision::walk).
    int physicsStepsThisFrame_ = 1;
    bool swimRising_ = false;
    bool swimDiving_ = false;
    bool wasAscending_ = false;   // Space held while flyingActive_
    /// The pitch keys' way this frame and last: 1 up, -1 down, 0 none.
    int nowPitchKeys_ = 0;
    int wasPitchKeys_ = 0;
    /// The pitch keys held for a mover that always pitches, off the water
    /// and the air (bit 1 up, bit 2 down), this frame and last.
    int nowAimKeys_ = 0;
    int wasAimKeys_ = 0;
    bool wasDescending_ = false;  // X held while flyingActive_
    /// True while the tile under a position has not finished streaming, which
    /// is when there is no floor to find and gravity must wait for one.
    [[nodiscard]] bool groundNotStreamedYet(float x, float y) const;
    std::function<bool(const glm::vec3&, const glm::vec3&, bool)> objectComing_;
    core::ground_coming::Hold objectHold_;
    bool objectHeld_ = false;

    bool rotationSuppressed_ = false;
    bool cinematicKeysHeld_ = false;
    KeysHeldIntoTyping heldIntoTyping_;
    bool steering_ = false;
    bool moveForwardActive = false;
    bool moveBackwardActive = false;
    bool strafeLeftActive = false;
    bool strafeRightActive = false;
    bool turningLeftActive = false;
    bool turningRightActive = false;

    // Movement callback
    MovementCallback movementCallback;
    MoverStateHooks moverState_;
    std::optional<float> frameSeconds_;
    /// What the step left the mover doing, against what its flags say.
    [[nodiscard]] MoverStep moverStep() const;
    /// FALLING made to say what the step did.
    void tellFall();
    StandUpCallback standUpCallback_;
    bool sitDownAsked_ = false;
    SitDownCallback sitDownCallback_;

    // Movement speeds
    bool useWoWSpeed = false;
    static constexpr float WOW_RUN_SPEED = 7.0f;     // Normal run (WotLK)
    static constexpr float WOW_WALK_SPEED = 2.5f;    // Walk
    static constexpr float WOW_BACK_SPEED = 4.5f;    // Backpedal
    static constexpr float WOW_TURN_SPEED = 180.0f;  // Keyboard turn deg/sec
    static constexpr float WOW_GRAVITY = -19.29f;
    static constexpr float WOW_JUMP_VELOCITY = 7.96f;

    // Server-driven speed overrides (0 = use hardcoded default)
    float runSpeedOverride_ = 0.0f;
    float walkSpeedOverride_ = 0.0f;
    bool walkMode_ = false;
    float swimSpeedOverride_ = 0.0f;
    float swimBackSpeedOverride_ = 0.0f;
    float flightSpeedOverride_ = 0.0f;
    float flightBackSpeedOverride_ = 0.0f;
    float runBackSpeedOverride_ = 0.0f;
    float turnRateOverride_ = 0.0f;  // rad/s; 0 = WOW_TURN_SPEED default (π rad/s)
    // Server-driven root state: when true, block all horizontal movement input.
    bool movementRooted_ = false;
    bool moverNoStrafe_ = false;  ///< the mover's flags2 0x1
    bool moverNoJump_ = false;    ///< the mover's flags2 0x2
    bool moverHeld_ = false;      ///< 0x0074ba40: the mover may not move
    bool moverKeysMove_ = true;
    bool moverKeysTurn_ = true;
    bool moverMouseTurns_ = true;
    bool forwardBackStopped_ = false;  ///< 0x0071ae10 with the input's +4 0x10000 kept
    bool yawFollowsVehicleCamera_ = false;  ///< a driver's vehicle camera turns the camera (0x00604490)
    // Server-driven gravity disable (levitate/hover): skip gravity accumulation.
    bool gravityDisabled_ = false;
    // Server-driven feather fall: cap downward velocity to slow-fall terminal.
    bool portHoverOver_ = false;  // hovering has ended since the last step
    bool featherFallActive_ = false;
    // Server-driven water walk: the liquid's surface is ground (portMove).
    bool waterWalkActive_ = false;
    bool moverGhost_ = false;
    // Player-controlled flight (CAN_FLY + FLYING): 3D movement, no gravity.
    bool flyingActive_ = false;
    bool flightAirborne_ = false;
    float flightPitchDeg_ = 0.0f;
    /// The swimming unit's pitch (mover +0x24), in degrees, nose up.
    float swimPitchDeg_ = 0.0f;
    // Server-driven hover (HOVER flag): float at fixed height above ground.
    bool hoverActive_ = false;
    bool mounted_ = false;
    float mountHeightOffset_ = 0.0f;
    bool externalMoving_ = false;
    bool serverMoved_ = false;
    /// The facing the Fear ease was last planned for, and whether one was.
    bool fearPlanned_ = false;
    float fearFacing_ = 0.0f;

    // Online mode: trust server position, don't prefer outdoors over WMO floors
    bool onlineMode = false;

    // Default spawn position (Goldshire Inn)
    glm::vec3 defaultPosition = glm::vec3(-9464.0f, 62.0f, 200.0f);
    float defaultYaw = 0.0f;
    float defaultPitch = -5.0f;

    // Spawn intro camera pan
    bool introActive = false;
    float introTimer = 0.0f;
    float introDuration = 0.0f;
    float introStartYaw = 0.0f;
    float introEndYaw = 0.0f;
    float introOrbitDegrees = 0.0f;
    float introStartPitch = -15.0f;
    float introEndPitch = -5.0f;
    float introStartDistance = 12.0f;
    float introEndDistance = 10.0f;

    // Idle camera: triggers intro pan after IDLE_TIMEOUT seconds of no input
    float idleTimer_ = 0.0f;
    bool idleOrbit_ = false;  // true when current intro pan is an idle orbit (loops)
    bool idleOrbitEnabled_ = true;
    static constexpr float IDLE_TIMEOUT = 120.0f; // 2 minutes

    // Last known safe position (saved periodically when grounded on real geometry)
    bool hasLastSafe_ = false;
    glm::vec3 lastSafePos_ = glm::vec3(0.0f);
    float safePosSaveTimer_ = 0.0f;
    bool hasRealGround_ = false; // True only when terrain/WMO/M2 floor is detected
    static constexpr float SAFE_POS_SAVE_INTERVAL = 2.0f; // Save every 2 seconds


    // The camera's shakes (0x00606970) and the clock they run on.
    std::vector<camera_shake::Active> shakes_;
    float shakeClock_     = 0.0f;
    float shakeScale_     = 1.0f;  ///< the player's Camera shake setting

    // Server-authored drunkenness (0 sober, 1 smashed).
    float intoxication_ = 0.0f;
    float intoxicationTime_ = 0.0f;
};

} // namespace rendering
} // namespace wowee
