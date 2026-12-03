#pragma once
#ifndef CATA_SRC_FP3D_HELD_H
#define CATA_SRC_FP3D_HELD_H

// FP3D: what the hands hold, and context actions that use it (client actions, only while the bridge is active).
// CDDA has one hand slot (the wielded item). The off hand (left) holds one carried item: it is marked with an
// item var holding a token the avatar keeps too, so it stays in its pocket for CDDA's rules (weight, volume),
// saves keep it, and once it leaves the avatar (dropped, wielded, traded) it isn't held again on return. The off
// hand is empty while the wielded item needs both hands or the left arm is broken; an off-hand strike (hands.h)
// hits with the held item.
//   fp3d_hold_off        pick a carried one-handed item to hold in the off hand (an item_select prompt; a
//                        message, not CDDA's popup, when nothing fits)
//   fp3d_stow_off        put it away
//   fp3d_use_<DIR>       use what the hands hold on the square in direction DIR (as hands.h), first that fits:
//                        a hose + a container in the other hand + a vehicle: siphon its tank into the container;
//                        a held container with liquid + a vehicle with a tank that takes it: pour it in (refuel);
//                        a held container + liquid there (river, lake, keg, barrel, puddle): fill it;
//                        else CDDA's examine of the square. No menus unless CDDA must ask (which tank).
// A liquid fill runs one turn per second of wall time (watched_activity), so the client can show it filling.
//   fp3d_fire_off        aim and fire the gun held in the off hand, as CDDA's fire does for the wielded one
//
// Off-hand guns (2026-12-01). CDDA aims and fires one gun, the wielded one. FP3D also aims the off-hand gun
// (fp3d_fire_off, aim_activity_actor::use_offhand) and, while either held gun aims, fires the other from that
// same aim (the target request's FIRE_OTHER): CDDA keeps one aim per character (its recoil), and every shot
// spoils it. CDDA's own rules decide the rest: its fire checks, and fire_gun's recoil, dispersion, skill, ammo
// and moves. An off-hand gun is held in one hand (a two-handed one can't be held there) and fired with one: a
// FIRE_TWOHAND gun is refused with CDDA's message.

#include <cstdint>
#include <string>

#include "coords_fwd.h"

class Character;
class avatar;
class input_context;
class item;
class item_location;
class map;

namespace fp3d
{
void register_held_actions( input_context &ctxt );
bool is_held_action( const std::string &action );
// Runs a held action; true when something happened (moves spent or an activity started).
bool held_action( avatar &u, const std::string &action );
// The item held in the off hand, or an empty location.
item_location offhand_item( avatar &u );
// Why the off hand can't hold anything now ("" = it can): a two-handed weapon wielded, a broken left arm.
std::string offhand_unavailable( avatar &u );
// Holds the carried item `loc` in the off hand (what was held there is put away). Spends no moves.
// "" when held, otherwise why not.
std::string hold_carried( avatar &u, const item_location &loc );
// Forgets an item copy's off-hand mark (the item moves into a container or onto the ground).
void clear_offhand_mark( item &it );
// Marks an item copy about to be held (never a valid token): it stays its own stack when it's put among
// carried things it would otherwise merge with (ammo, rocks). hold_carried then marks it for real.
void mark_offhand_pending( item &it );
// The gun held in the off hand (not a lone gunmod), or an empty location.
item_location offhand_gun( avatar &u );
// CDDA's refusal for firing `gun` with one hand (FIRE_TWOHAND, on the gun or its current mode); "" when it may.
std::string one_hand_fire_refusal( const item &gun );
// The gun `who` aims or fires now: the avatar's off-hand gun inside an aim_hand_scope for the off hand, else the
// wielded item (what CDDA assumes). RAS_time, target_ui's RELOAD_AND_SHOOT ammo choice and the shot plan use it.
item_location aimed_gun( const Character &who );
// While it lives, aimed_gun() names the hand `offhand` says (nests; aim_activity_actor's do_turn and finish).
class aim_hand_scope
{
    public:
        explicit aim_hand_scope( bool offhand );
        ~aim_hand_scope();
        aim_hand_scope( const aim_hand_scope & ) = delete;
        aim_hand_scope &operator=( const aim_hand_scope & ) = delete;
    private:
        bool previous_;
};
// The other held gun FIRE_OTHER would fire now, while the gun in the `aim_offhand` hand aims from `from` at `at`:
// it passes CDDA's fire checks for its current mode (quietly) and reaches `at`. nullptr when there is none.
const item *fire_other_candidate( avatar &u, const map &here, bool aim_offhand, const tripoint_bub_ms &from,
                                  const tripoint_bub_ms &at );
// The aim's reload request for the off-hand gun (aim_activity_actor::finish): CDDA's reload of it with its ammo
// menu, as reload_wielded() does for the wielded gun.
void reload_offhand_gun( item_location &gun );
// FIRE_OTHER, from aim_activity_actor::finish: fires the gun held in the hand that isn't aiming at `target`, from
// the current aim, after CDDA's checks for it (its messages say why not; then the shot plan goes).
void fire_other_gun( Character &who, map &here, const tripoint_bub_ms &target, bool aim_offhand );
// True while the avatar runs an activity the client shows as it happens (a liquid fill): paced in real time.
bool watched_activity( const avatar &u );

struct hand_view {
    bool held = false;
    uint64_t uid = 0;            // the item's handle, as the snapshot lists it; 0 = it has none yet
    std::string id;              // itype id
    std::string name;            // display name, no colour tags
    std::string liquid;          // the liquid inside ("" none)
    int64_t ml = 0;              // volume inside a container
    int64_t capacity_ml = 0;     // container capacity (0: not a container)
};
struct held_view {
    uint64_t seq = 0;            // bumps on every publish
    int64_t turn = 0;
    hand_view main;              // wielded (right hand)
    hand_view off;               // off hand (left)
    std::string activity;        // the avatar's activity id ("" none)
};
// Sim side: copies the hands for the client. Called before every request and once per turn.
void publish_held();
// Client side.
held_view latest_held();
// Between two games: nothing held is published (seq keeps counting).
void clear_held();
} // namespace fp3d

#endif // CATA_SRC_FP3D_HELD_H
