#pragma once

// Vehicles and their passengers as the client keeps them.
//
// A unit is a vehicle while it has a Vehicle.dbc row: the create block's
// UPDATEFLAG_VEHICLE names it, and SMSG_SET_VEHICLE_REC_ID (0x4a7, wowee's
// SMSG_PLAYER_VEHICLE_DATA) sets or resets it for any unit (the unit's
// vehicle component).
//
// A unit rides one while its movement says it is on a transport that is a
// vehicle: the transport guid and the seat byte. The seat's VehicleSeat.dbc row
// is the vehicle row's seat column for it.

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

namespace wowee::game::vehicle {

/// Vehicle.dbc has eight seat columns, and a seat byte of 8 or more names none.
inline constexpr uint32_t kSeatCount = 8;

/// VehicleSeat.dbc Flags (+4) the client draws by.
inline constexpr uint32_t kSeatFlagHasRideAnim = 0x2;         ///< case 3
inline constexpr uint32_t kSeatFlagHasUpperRideAnim = 0x4;
inline constexpr uint32_t kSeatFlagHidePassenger = 0x200;     ///< the passenger is hidden
/// FlagsB (+0xb4): the passenger mirrors the vehicle's animations.
inline constexpr uint32_t kSeatFlagBMirrorsVehicle = 0x10000;

/// A VehicleSeat.dbc row (WotLK: 58 columns, 232 bytes), the columns the client
/// draws a passenger by.
struct SeatRecord {
    uint32_t id = 0;
    uint32_t flags = 0;                   ///< +0x04
    int32_t attachmentId = -1;            ///< +0x08, an index
    glm::vec3 attachmentOffset{0.0f};     ///< +0x0c
    float enterPreDelay = 0.0f;           ///< +0x18
    float enterSpeed = 0.0f;              ///< +0x1c
    float enterGravity = 0.0f;            ///< +0x20
    float enterMinDuration = 0.0f;        ///< +0x24
    float enterMaxDuration = 0.0f;        ///< +0x28
    float enterMinArcHeight = 0.0f;       ///< +0x2c
    float enterMaxArcHeight = 0.0f;       ///< +0x30
    int32_t enterAnimStart = -1;          ///< +0x34
    int32_t enterAnimLoop = -1;           ///< +0x38
    int32_t rideAnimStart = -1;           ///< +0x3c
    int32_t rideAnimLoop = -1;            ///< +0x40
    int32_t rideUpperAnimStart = -1;      ///< +0x44
    int32_t rideUpperAnimLoop = -1;       ///< +0x48
    float exitPreDelay = 0.0f;            ///< +0x4c
    float exitSpeed = 0.0f;               ///< +0x50
    float exitGravity = 0.0f;             ///< +0x54
    float exitMinDuration = 0.0f;         ///< +0x58
    float exitMaxDuration = 0.0f;         ///< +0x5c
    float exitMinArcHeight = 0.0f;        ///< +0x60
    float exitMaxArcHeight = 0.0f;        ///< +0x64
    int32_t exitAnimStart = -1;           ///< +0x68
    int32_t exitAnimLoop = -1;            ///< +0x6c
    int32_t exitAnimEnd = -1;             ///< +0x70
    float passengerYaw = 0.0f;            ///< +0x74
    float passengerPitch = 0.0f;          ///< +0x78
    float passengerRoll = 0.0f;           ///< +0x7c
    int32_t passengerAttachmentId = -1;   ///< +0x80, the passenger model's own
    int32_t vehicleEnterAnim = -1;        ///< +0x84
    int32_t vehicleExitAnim = -1;         ///< +0x88
    int32_t vehicleRideAnimLoop = -1;     ///< +0x8c
    int32_t vehicleEnterAnimBone = 0;     ///< +0x90, a key bone
    int32_t vehicleExitAnimBone = 0;      ///< +0x94
    int32_t vehicleRideAnimLoopBone = 0;  ///< +0x98
    float vehicleEnterAnimDelay = 0.0f;   ///< +0x9c
    float vehicleExitAnimDelay = 0.0f;    ///< +0xa0
    uint32_t vehicleAbilityDisplay = 0;   ///< +0xa4, 1 hands the action bar to the vehicle
    uint32_t enterUISoundId = 0;          ///< +0xa8
    uint32_t exitUISoundId = 0;           ///< +0xac
    uint32_t uiSkin = 0;                  ///< +0xb0
    uint32_t flagsB = 0;                  ///< +0xb4
    float cameraEnteringDelay = 0.0f;     ///< +0xb8
    float cameraEnteringDuration = 0.0f;  ///< +0xbc
    float cameraExitingDelay = 0.0f;      ///< +0xc0
    float cameraExitingDuration = 0.0f;   ///< +0xc4
    glm::vec3 cameraOffset{0.0f};         ///< +0xc8
    float cameraPosChaseRate = 0.0f;      ///< +0xd4
    float cameraFacingChaseRate = 0.0f;   ///< +0xd8
    float cameraEnteringZoom = 0.0f;      ///< +0xdc
    float cameraSeatZoomMin = 0.0f;       ///< +0xe0
    float cameraSeatZoomMax = 0.0f;       ///< +0xe4
};

/// A Vehicle.dbc row (WotLK: 40 columns, 160 bytes).
struct VehicleRecord {
    uint32_t id = 0;
    uint32_t flags = 0;
    float pitchMin = 0.0f;                       ///< +0x10
    float pitchMax = 0.0f;                       ///< +0x14
    std::array<uint32_t, kSeatCount> seatIds{};  ///< +0x18
    /// What the camera's pitch is turned by into the aim.
    float mouseLookOffsetPitch = 0.0f;           ///< +0x38
    float cameraFadeDistScalarMin = 0.0f;        ///< +0x3c
    float cameraFadeDistScalarMax = 0.0f;        ///< +0x40
    float cameraPitchOffset = 0.0f;              ///< +0x44
    float cameraYawOffset = 0.0f;                ///< +0x84
    uint32_t uiLocomotionType = 0;               ///< +0x88, the minimap's icon
    uint32_t uiIndicatorId = 0;                  ///< +0x90
    /// The aim preview's columns (MsslTrgt*, +0x50.. +0x8c), read
    /// (game/vehicle_aim_arc.hpp).
    float aimTurnLingering = 0.0f;               ///< +0x50, seconds
    float aimPitchLingering = 0.0f;              ///< +0x54
    float aimMouseLingering = 0.0f;              ///< +0x58
    float aimEndOpacity = 0.0f;                  ///< +0x5c
    float aimArcSpeed = 0.0f;                    ///< +0x60
    float aimArcRepeat = 0.0f;                   ///< +0x64
    float aimArcWidth = 0.0f;                    ///< +0x68
    std::array<float, 2> aimImpactRadius{};      ///< +0x6c, +0x70
    std::string aimArcTexture;                   ///< +0x74
    std::string aimImpactTexture;                ///< +0x78
    std::array<std::string, 2> aimImpactModel;   ///< +0x7c, +0x80
    float aimImpactTexRadius = 0.0f;             ///< +0x8c
};

/// VehicleSeat Flags and FlagsB the vehicle interface reads.
inline constexpr uint32_t kSeatFlagCanSwitch = 0x4000000;
inline constexpr uint32_t kSeatFlagHasVehicleUI = 0x20000000;
inline constexpr uint32_t kSeatFlagBEjectable = 0x20;
/// Vehicle.dbc Flags the aim reads.
inline constexpr uint32_t kVehicleFlagPitchLimits = 0x40;
inline constexpr uint32_t kVehicleFlagAimAngle = 0x400;
inline constexpr uint32_t kVehicleFlagAimPower = 0x800;
/// Vehicle.dbc Flags 0x10000000: the vehicle is one the maps draw.
///
/// The list is built on the unit side and not by the map at all. Where a unit's
/// vehicle block is made - the same block the client reads back as its
/// vehicle row - and that row carries this bit, the unit's guid goes onto
/// the BattlefieldInfo vehicle list (which takes a guid off the list before
/// putting it back and stops at 40 entries). GetBattlefieldVehicleInfo answers
/// the vehicle's type only for a row with the bit, and nil for one without.
/// Twenty-eight of this install's 412 rows carry it.
inline constexpr uint32_t kVehicleFlagShownOnMap = 0x10000000;

/// The client's names for a vehicle row's uiLocomotionType (+0x88): the
/// five-entry string table, which GetBattlefieldVehicleInfo hands out as the
/// vehicle's type and the minimap's icon picker reads the same way.
/// worldmapframe.lua's VEHICLE_TEXTURES is keyed by these strings - "Idle",
/// which one row here names, is in no texture table, so that vehicle is hidden
/// rather than drawn wrongly. This install's column runs 0..4: 401 rows at
/// "Drive", 5 "Fly", 4 "Idle", and one row each of the two airships, which is
/// what the two 64-pixel icons on the map are.
inline constexpr std::array<const char*, 5> kUiLocomotionNames{
    "Drive", "Fly", "Idle", "Airship Horde", "Airship Alliance"};

/// VehicleUIIndicator.dbc (ID, BackgroundTexture) and its VehicleUIIndSeat rows
/// (ID, VehicleUIIndicatorID, VirtualSeatIndex, XPos, YPos), which the client
/// gathers for an indicator in their id order.
struct UIIndicatorSeat {
    uint32_t id = 0;
    uint32_t indicatorId = 0;
    uint32_t virtualSeatIndex = 0;  ///< +0x8
    float x = 0.0f;                 ///< +0xc
    float y = 0.0f;                 ///< +0x10
};
struct UIIndicator {
    uint32_t id = 0;
    std::string backgroundTexture;
    std::vector<UIIndicatorSeat> seats;
    bool present = false;  ///< it has a VehicleUIIndicator row
};

/// Vehicle.dbc and VehicleSeat.dbc by id.
class VehicleTables {
public:
    void addVehicle(const VehicleRecord& row) { vehicles_[row.id] = row; }
    void addSeat(const SeatRecord& row) { seats_[row.id] = row; }
    void addIndicator(uint32_t id, std::string backgroundTexture);
    /// An indicator seat, kept with its indicator in id order.
    void addIndicatorSeat(const UIIndicatorSeat& seat);
    [[nodiscard]] const UIIndicator* indicator(uint32_t id) const;
    [[nodiscard]] const VehicleRecord* vehicle(uint32_t id) const;
    [[nodiscard]] const SeatRecord* seatById(uint32_t id) const;
    /// The row for a vehicle's seat: its seat column, nothing for a seat of 8
    /// or more, an unknown vehicle or an empty column.
    [[nodiscard]] const SeatRecord* seat(uint32_t vehicleId, uint8_t seatIndex) const;
    [[nodiscard]] bool empty() const { return vehicles_.empty(); }

private:
    std::unordered_map<uint32_t, VehicleRecord> vehicles_;
    std::unordered_map<uint32_t, SeatRecord> seats_;
    std::unordered_map<uint32_t, UIIndicator> indicators_;
};

/// A unit in a seat: its vehicle, the seat and its facing on it - the
/// movement's transport orientation, which the client turns the passenger by.
struct Passenger {
    uint64_t vehicleGuid = 0;
    uint8_t seat = 0;
    float facing = 0.0f;
};

/// Which units are vehicles and who rides them.
class VehicleRoster {
public:
    /// The unit's Vehicle.dbc row; 0 makes it no vehicle.
    void setVehicleId(uint64_t guid, uint32_t vehicleId);
    [[nodiscard]] uint32_t vehicleId(uint64_t guid) const;

    /// What a unit's movement says of its transport. A transport and a seat
    /// byte under 8 seat it; anything else takes it out of any seat. Whether
    /// the transport is a vehicle is asked when it is drawn, since the
    /// passenger can come into view before its vehicle does. `animated` says
    /// the change is moved through (+0xa30 0x20000000): from a monster move, an
    /// 0xED movement packet. Answers whether that changes its seat.
    bool setTransport(uint64_t guid, uint64_t transportGuid, int8_t seat, float facing, bool animated = false);
    void leave(uint64_t guid) { setTransport(guid, 0, -1, 0.0f); }
    /// The unit's movement flags2 (+0x7d0), whose 0x40 makes a leaving one of
    /// its own will.
    void setMoveFlags2(uint64_t guid, uint32_t flags2);
    [[nodiscard]] uint32_t moveFlags2(uint64_t guid) const;
    /// The unit's pitch as its last movement said (+0x7c0 of its movement).
    void setPitch(uint64_t guid, float pitch);
    [[nodiscard]] float pitch(uint64_t guid) const;
    /// How the unit's last change of seat came about, until it is taken.
    struct SeatChange {
        bool animated = false;
        bool voluntary = false;
    };
    [[nodiscard]] std::optional<SeatChange> takeChange(uint64_t guid);
    [[nodiscard]] std::optional<Passenger> passenger(uint64_t guid) const;
    [[nodiscard]] const std::unordered_map<uint64_t, Passenger>& passengers() const { return passengers_; }

    /// Where each unit is on its way into, in or out of its seat - its
    /// passenger component's state (+0xf60 +0x14), 0 for none - as the
    /// drawing side steps it; and the tables the seats are read from.
    void setSeatState(uint64_t guid, uint8_t state);
    /// The passengers have gone with their world: in no seat's state any more.
    void forgetSeatStates() { seatStates_.clear(); }
    [[nodiscard]] uint8_t seatState(uint64_t guid) const;
    /// A seated unit asked its vehicle for a seat change (its passenger
    /// component's +0x10 0x8 and +0x4c): asked until its seat state next
    /// changes or 2 s pass.
    void markSeatChangeAsked(uint64_t guid, uint32_t nowMs);
    [[nodiscard]] bool seatChangeAsked(uint64_t guid, uint32_t nowMs) const;
    /// The server let the asked seat change go.
    void cancelSeatChangeAsked(uint64_t guid) { seatChangeAskedMs_.erase(guid); }
    void setTables(const VehicleTables* tables) { tables_ = tables; }
    [[nodiscard]] const VehicleTables* tables() const { return tables_; }
    /// The VehicleSeat row of the unit's seat, whatever its state: its
    /// transport's vehicle row's column for its seat.
    [[nodiscard]] const SeatRecord* seatOf(uint64_t guid) const;
    [[nodiscard]] const VehicleRecord* vehicleOf(uint64_t guid) const;

    /// The vehicle a unit's seats are counted from: up its chain of transports
    /// while each is a vehicle's or a player's guid, to `stopAt` where it is
    /// met; else the unit itself where it is a vehicle. `known` says whether an
    /// object is in view.
    [[nodiscard]] uint64_t rootVehicle(uint64_t guid, uint64_t stopAt,
                                       const std::function<bool(uint64_t)>& known) const;
    /// The passenger in a vehicle's seat, 0 for none.
    [[nodiscard]] uint64_t occupant(uint64_t vehicleGuid, uint8_t seat) const;
    /// Kept by the client at +0x16d: a bit for each seat the vehicle's row has
    /// that no passenger sits in.
    [[nodiscard]] uint8_t emptySeats(uint64_t vehicleGuid) const;
    /// How many seats the interface shows for a vehicle: its seat columns that
    /// name a seat, each seat a vehicle that is no player rides in taken by
    /// that vehicle's own.
    [[nodiscard]] uint32_t uiSeatCount(uint64_t vehicleGuid, const std::function<bool(uint64_t)>& isPlayer) const;
    /// The vehicle and seat of the interface's seat `index` (0-based), in that
    /// same order.
    struct UISeat {
        uint64_t vehicleGuid = 0;
        uint8_t seat = 0;
    };
    [[nodiscard]] std::optional<UISeat> uiSeat(uint64_t vehicleGuid, uint32_t index,
                                               const std::function<bool(uint64_t)>& isPlayer) const;

    /// The unit went out of view: neither a vehicle nor in a seat.
    void forget(uint64_t guid);
    void clear();

private:
    std::unordered_map<uint64_t, uint32_t> vehicleIds_;
    std::unordered_map<uint64_t, Passenger> passengers_;
    std::unordered_map<uint64_t, uint32_t> moveFlags2_;
    std::unordered_map<uint64_t, float> pitches_;
    std::unordered_map<uint64_t, SeatChange> changes_;
    std::unordered_map<uint64_t, uint8_t> seatStates_;
    std::unordered_map<uint64_t, uint32_t> seatChangeAskedMs_;
    const VehicleTables* tables_ = nullptr;
};

/// The pitch a vehicle row lets its aim take: PitchMin..PitchMax with Flags
/// 0x40, else a quarter turn either way.
struct AimLimits {
    float min = -1.5707964f;
    float max = 1.5707964f;
};
[[nodiscard]] inline AimLimits aimLimits(const VehicleRecord* row) {
    if (row && (row->flags & kVehicleFlagPitchLimits)) return {row->pitchMin, row->pitchMax};
    return {};
}
/// A pitch asked of a unit, held in its row's limits; a unit with no row takes
/// it as asked.
[[nodiscard]] inline float clampAim(const VehicleRecord* row, float pitch) {
    if (!row) return pitch;
    const AimLimits l = aimLimits(row);
    if (pitch < l.min) return l.min;
    if (l.max <= pitch) return l.max;
    return pitch;
}
/// Vehicle.dbc Flags that say how the mouse aims a steered vehicle.
inline constexpr uint32_t kVehicleFlagMouseAims = 0x40000;
inline constexpr uint32_t kVehicleFlagAimByCamera = 1u << 30;  // 0x40000000
/// Movement flags swimming (0x200000) and flying (0x2000000), and flags2 0x20,
/// pitching allowed whatever the state.
inline constexpr uint32_t kMoveSwimmingOrFlying = (1u << 21) | (1u << 25);
inline constexpr uint32_t kMove2AlwaysPitch = 0x20;

/// How the mouse, steering (right button or mouselook), aims the vehicle the
/// player moves (T668).
enum class MouseAim {
    None,    ///< not at all
    Direct,  ///< the mouse's up and down turn the aim, the camera's pitch kept
    Camera,  ///< the camera turns as ever and the aim follows its pitch
};
[[nodiscard]] inline MouseAim mouseAim(const VehicleRecord* row, uint32_t moveFlags, uint32_t moveFlags2) {
    if (!row) return MouseAim::None;
    const bool swimOrFly = (moveFlags & kMoveSwimmingOrFlying) != 0;
    // A mover that may always pitch, on the ground, aims by the mouse only
    // where its row has 0x40000.
    if ((moveFlags2 & kMove2AlwaysPitch) && !swimOrFly && (row->flags & kVehicleFlagMouseAims) == 0) {
        return MouseAim::None;
    }
    if (!swimOrFly && (row->flags & (kVehicleFlagMouseAims | kVehicleFlagAimByCamera)) == kVehicleFlagMouseAims) {
        return MouseAim::Direct;
    }
    return MouseAim::Camera;
}
/// The aim the camera's pitch asks for: the camera's pitch the other way, plus
/// the row's MouseLookOffsetPitch - held in the row's limits after.
/// `cameraPitch` in the client's sense, down positive (the camera's +0x130 +
/// +0x120 within +-1.5533): a Salvaged Demolisher (offset 0.785, limits
/// 0..1.047) throws at 45 degrees, its farthest, with the camera level, shorter
/// as it looks down.
[[nodiscard]] inline float aimFromCameraPitch(const VehicleRecord* row, float cameraPitch) {
    constexpr float kLimit = 1.5533431f;
    if (cameraPitch < -kLimit) cameraPitch = -kLimit;
    if (cameraPitch > kLimit) cameraPitch = kLimit;
    return clampAim(row, -cameraPitch + (row ? row->mouseLookOffsetPitch : 0.0f));
}
/// The aim after the mouse turned it by `downStep` from `from`.
[[nodiscard]] inline float aimAfterMouseStep(const VehicleRecord* row, float from, float downStep) {
    return clampAim(row, from - downStep);
}

/// A pitch as a share of the limits, 0 where they are one.
[[nodiscard]] inline float normalizedAim(const VehicleRecord* row, float pitch) {
    const AimLimits l = aimLimits(row);
    const float range = l.max - l.min;
    if (range <= 0.0001f && range >= -0.0001f) return 0.0f;
    return (pitch - l.min) / range;
}
/// The aim's power as VehicleAimSetNormPower keeps it: below 0 is 0 and 1 or
/// more is 1.
[[nodiscard]] inline float clampAimPower(float power) {
    if (power < 0.0f) return 0.0f;
    if (1.0f <= power) return 1.0f;
    return power;
}

/// Whether the bonus bar holds the pet's actions: the player looks through its pet
/// (PLAYER_FARSIGHT is the pet) and the pet has some (pet::petHasActions); where the pet is the
/// vehicle the player sits in, only from a seat whose VehicleAbilityDisplay is 1 (a seat with no
/// row lets it).
[[nodiscard]] inline bool petActionsOnBonusBar(uint64_t farsight, uint64_t pet, bool petHasActions,
                                               bool petIsPlayersVehicle, const SeatRecord* playerSeat) {
    if (farsight == 0 || pet != farsight || !petHasActions) return false;
    if (petIsPlayersVehicle && playerSeat) return playerSeat->vehicleAbilityDisplay == 1;
    return true;
}

/// What UnitVehicleSeatInfo answers for a seat.
struct UISeatInfo {
    const char* controlType = "None";  ///< "Root"/"Child" for Flags 0x800
    uint64_t occupant = 0;
    bool ejectable = false;      ///< FlagsB 0x20
    bool canSwitchSeats = false; ///< Flags 0x4000000
};
[[nodiscard]] std::optional<UISeatInfo> uiSeatInfo(const VehicleRoster& roster, uint64_t rootGuid, uint32_t index,
                                                   const std::function<bool(uint64_t)>& isPlayer);

/// A guid the transport chain is walked through: a vehicle's (high 0xF15x) or a
/// player's.
[[nodiscard]] inline bool isVehicleGuid(uint64_t guid) {
    return (static_cast<uint32_t>(guid >> 32) & 0xf0f00000u) == 0xf0500000u;
}
[[nodiscard]] inline bool isPlayerGuid(uint64_t guid) {
    return (guid & 0xf000000000000000ull) == 0 && (guid & 0xf07fffffffffffffull) != 0;
}

}  // namespace wowee::game::vehicle
