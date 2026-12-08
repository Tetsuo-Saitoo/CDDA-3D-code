#pragma once
#ifndef CATA_SRC_FP3D_EVENTS_H
#define CATA_SRC_FP3D_EVENTS_H

// FP3D block B4: things that happened, for sound, one-shot animations, effects and the message feed. See
// contracts/events.md. Hooks in CDDA's code emit on the sim thread, only while events are enabled and only what
// the player perceives; the client drains the queue. Each event carries the seq of the snapshot that shows its
// outcome, so the client plays it when it shows that snapshot.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "coordinates.h"
#include "fp3d/bridge.h"

class Character;
class Creature;
class item;
class map;
struct dealt_damage_instance;
struct weakpoint;

namespace fp3d
{

enum class event_kind : uint8_t {
    sound, message, attack, damage, projectile, explosion, death, anim, turn_end, lightning, item_result, misfire,
    work_result, map_result
};
// How many kinds there are (tables indexed by kind).
constexpr size_t event_kind_count = static_cast<size_t>( event_kind::map_result ) + 1;

struct event {
    event_kind kind = event_kind::turn_end;
    int64_t turn = 0;              // game turn it happened in
    uint64_t seq = 0;              // the snapshot that shows its outcome
    uint64_t uid = 0;              // actor: attacker, shooter, damaged / dying / busy creature (0 none)
    uint64_t other = 0;            // attack target, creature a projectile hit (0 none)
    ui_point pos;                  // sound source, attack target, explosion centre, death place (absolute)
    int32_t amount = 0;            // sound volume, damage dealt, explosion radius, attack technique family, the
                                   // avatar's gun hand of a projectile (shot_hand_scope)
    int32_t heard = 0;             // sound: volume at the player's ears
    uint32_t type = 0;             // session table index, see contracts/events.md
    uint32_t detail = 0;           // sound category, message type, body part index, attack hit (1) / miss (0)
    std::string text;              // message text without colour tags, sound description, attack technique name
    std::vector<ui_point> path;    // projectile path from the shooter (cap 256), explosion area (cap 1024)
};

constexpr size_t max_events = 4096;        // queued; overflow drops the oldest sound / anim / turn_end first
constexpr size_t max_event_text = 1024;    // bytes
constexpr size_t max_projectile_path = 256;
constexpr size_t max_explosion_area = 1024;
constexpr int max_technique_family = 5;    // attack: 0 none, 1 strike, 2 down, 3 stun, 4 disarm, 5 push (swing.h)

extern std::atomic<bool> events_on;
inline bool events_enabled()
{
    return events_on.load( std::memory_order_relaxed );
}
void set_events_enabled( bool on );
// Client side: appends all queued events to `out`. Returns how many were dropped since the last drain.
size_t drain_events( std::vector<event> &out );
void reset_events();

// Hooks, sim thread. Callers check events_enabled() first so a disabled bus costs one load.
void on_sound( const tripoint_bub_ms &p, int volume, int heard, int category, const std::string &description,
               const std::string &id, const std::string &variant );
void on_message( const std::string &text, int type );
// One per swing. `technique` and `family` (fp3d/swing.h swing_note) are sent only with the avatar's own hit: the
// technique's name in `text`, its family in `amount`; any other attack has "" and 0.
void on_attack( const Creature &attacker, const Creature &target, const std::string &weapon, bool hit,
                const std::string &technique = std::string(), int family = 0 );
// `source` (may be null) becomes `other` only when it is the player or a creature the player sees, else 0.
// `wp` (may be null): the weak point the hit landed on (absorb_hit); a monster's is sent as `text` when its id is a
// plain id (weakpoint_text), else `text` is "".
void on_damage( const Creature &target, const Creature *source, const std::string &body_part, int amount,
                const dealt_damage_instance &dealt, const weakpoint *wp = nullptr );
// The longest weak point id a damage event names.
constexpr size_t max_weakpoint_id = 32;
// A weak point id as damage events send it: ASCII letters, digits and '_', not starting with a digit, at most
// max_weakpoint_id bytes; anything else (a mod's id with spaces or markup, an empty one) is "".
std::string weakpoint_text( const std::string &id );
// The ammo of the gun shot in progress (Character::fire_gun): projectile events sent inside the scope carry its
// itype as `detail`, so a client can tell what flies (a 9 mm round, buckshot, an arrow) when nothing drops.
class shot_ammo_scope
{
    public:
        explicit shot_ammo_scope( const std::string &itype );
        ~shot_ammo_scope();
        shot_ammo_scope( const shot_ammo_scope & ) = delete;
        shot_ammo_scope &operator=( const shot_ammo_scope & ) = delete;
    private:
        std::string prev;
};
// Which of the avatar's held guns fires the round in progress (Character::fire_gun, one scope per round): 1 the
// wielded one, 2 the off-hand one (a gunmod on either counts as that gun), 0 anything else. The round's first
// projectile event takes it as `amount` (later pellets get 0), so a client kicks the gun that fired. The previous
// value comes back when the scope ends, so a round with no projectile (a misfire, a jam) leaves nothing behind.
class shot_hand_scope
{
    public:
        explicit shot_hand_scope( int hand );
        ~shot_hand_scope();
        shot_hand_scope( const shot_hand_scope & ) = delete;
        shot_hand_scope &operator=( const shot_hand_scope & ) = delete;
    private:
        int prev;
};
// `path` from the shooter's square; the projectile got as far as `end`.
void on_projectile( const map &here, const Creature *shooter, const std::vector<tripoint_bub_ms> &path,
                    const tripoint_bub_ms &end, const Creature *hit, const std::string &thrown );
// Radius 0 = computed from `area`.
void on_explosion( const tripoint_bub_ms &centre, int radius, const std::vector<tripoint_bub_ms> &area,
                   const std::string &kind );
// The kind of a spell's area event: "spell:<damage type id>" when the id is 1-32 bytes of printable ASCII (it is
// JSON data, a mod's may hold anything), else "spell".
std::string spell_explosion_kind( const std::string &damage_type );
// The item behind explosions started in this scope (a grenade, C4, a rocket's ammo); explosion events carry
// its itype index in `detail` (0 = unknown, e.g. a vehicle or a monster).
class explosion_item_scope
{
    public:
        explicit explosion_item_scope( const std::string &itype );
        ~explosion_item_scope();
        explosion_item_scope( const explosion_item_scope & ) = delete;
        explosion_item_scope &operator=( const explosion_item_scope & ) = delete;
    private:
        std::string prev;
};
// The innermost explosion_item_scope's itype ("" outside one): CDDA queues blasts and sets them off later.
std::string current_explosion_item();
void on_death( const Creature &c );
void on_activity( const Character &ch, const std::string &activity );
void on_turn_end();
// CDDA's lightning flash (the `lightning` effect of its weather effects; npctalk.cpp). CDDA's own flag for it is
// cleared again before the turn ends, so a snapshot never shows it. `pos` is the player's square.
void on_lightning();
// An item action that carried a tag (bridge.h item_action) has run: `uid` is the item's handle (not a creature),
// `detail` the tag, `amount` 1 done or 0 refused, `text` why it was refused ("" when done or when nothing said why).
void on_item_result( uint64_t item_uid, uint32_t tag, bool done, const std::string &why );
// A trigger pull at which no round went off: CDDA's handle_gun_damage refused the shot (ranged.cpp fire_gun: a
// misfire from dirt or water, a malfunction, or a jam it set). `uid` the shooter, `pos` its square, `type` the
// gun's itype, `detail` 1 a misfire or malfunction, 2 the gun is jammed now. Sent when the player sees the shooter.
void on_misfire( const Character &shooter, const item &gun );
// A vehicle-work action that carried a tag (bridge.h vehicle_work_action) has run: `uid` is the vehicle's uid
// (not a creature), `detail` the tag, `amount` 1 the work was started or 0 refused, `text` why it was refused
// ("" when started, or when the player said no to CDDA's question).
void on_work_result( uint64_t vehicle_uid, uint32_t tag, bool done, const std::string &why );
// A map command that carried a tag (bridge.h map_command) has run: `pos` is its cell in overmap terrains (not
// squares), `detail` the tag, `amount` 1 done or 0 refused, `text` why it was refused ("" when done).
void on_map_result( const ui_point &cell, uint32_t tag, bool done, const std::string &why );

} // namespace fp3d

#endif // CATA_SRC_FP3D_EVENTS_H
