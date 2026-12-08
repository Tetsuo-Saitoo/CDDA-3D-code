#include "fp3d/events.h"

#include <algorithm>
#include <deque>
#include <mutex>
#include <utility>

#include "avatar.h"
#include "calendar.h"
#include "character.h"
#include "creature.h"
#include "damage.h"
#include "fp3d/gun_faults.h"
#include "fp3d/points.h"
#include "fp3d/snapshot.h"
#include "fp3d/swing.h"
#include "line.h"
#include "map.h"
#include "monster.h"
#include "mtype.h"
#include "output.h"
#include "weakpoint.h"

namespace fp3d
{

// The attack event's family cap is the last family (swing.h): a new family must raise it, not clamp to push.
static_assert( max_technique_family == technique_push, "max_technique_family must be the last technique family" );

std::atomic<bool> events_on{ false };

namespace
{
std::mutex queue_mutex;
std::deque<event> queue;
size_t dropped = 0;

bool low_priority( const event &e )
{
    return e.kind == event_kind::sound || e.kind == event_kind::anim || e.kind == event_kind::turn_end;
}

void push( event &&e )
{
    e.turn = to_turns<int64_t>( calendar::turn - calendar::turn_zero );
    e.seq = next_snapshot_seq();
    std::lock_guard<std::mutex> lk( queue_mutex );
    if( queue.size() >= max_events ) {
        // Nobody is draining (or not fast enough): lose a sound or anim before a message, damage or death.
        const auto victim = std::find_if( queue.begin(), queue.end(), low_priority );
        queue.erase( victim != queue.end() ? victim : queue.begin() );
        dropped++;
    }
    queue.push_back( std::move( e ) );
}

// Cut to max_event_text bytes without splitting a UTF-8 sequence.
std::string bounded_text( std::string s )
{
    if( s.size() > max_event_text ) {
        size_t n = max_event_text;
        while( n > 0 && ( static_cast<unsigned char>( s[n] ) & 0xC0 ) == 0x80 ) {
            n--;
        }
        s.resize( n );
    }
    return s;
}

bool player_sees( const Creature &c )
{
    return c.is_avatar() || get_avatar().sees( get_map(), c );
}

bool player_sees( const tripoint_bub_ms &p )
{
    return get_avatar().sees( get_map(), p );
}

ui_point abs_of( const tripoint_bub_ms &p )
{
    return to_ui_point( get_map().get_abs( p ) );
}

uint32_t item_index( const std::string &itype )
{
    return itype == "null" ? 0 : intern_id( id_kind::itype, itype );
}
} // namespace

void set_events_enabled( bool on )
{
    events_on.store( on );
}

size_t drain_events( std::vector<event> &out )
{
    std::lock_guard<std::mutex> lk( queue_mutex );
    out.insert( out.end(), std::make_move_iterator( queue.begin() ), std::make_move_iterator( queue.end() ) );
    queue.clear();
    return std::exchange( dropped, 0 );
}

void reset_events()
{
    std::lock_guard<std::mutex> lk( queue_mutex );
    queue.clear();
    dropped = 0;
}

void on_sound( const tripoint_bub_ms &p, int volume, int heard, int category, const std::string &description,
               const std::string &id, const std::string &variant )
{
    event e;
    e.kind = event_kind::sound;
    e.pos = abs_of( p );
    e.amount = volume;
    e.heard = heard;
    e.detail = static_cast<uint32_t>( category );
    e.type = intern_id( id_kind::sound, variant.empty() || id.empty() ? id : id + "/" + variant );
    e.text = bounded_text( description );
    push( std::move( e ) );
}

void on_message( const std::string &text, int type )
{
    event e;
    e.kind = event_kind::message;
    e.detail = static_cast<uint32_t>( type );
    e.text = bounded_text( strip_color_tags( text ) );
    push( std::move( e ) );
}

void on_attack( const Creature &attacker, const Creature &target, const std::string &weapon, bool hit,
                const std::string &technique, int family )
{
    if( !player_sees( attacker ) && !player_sees( target ) ) {
        return;
    }
    event e;
    e.kind = event_kind::attack;
    e.uid = creature_uid( attacker );
    e.other = creature_uid( target );
    e.pos = to_ui_point( target.pos_abs() );
    e.type = weapon.empty() ? 0 : item_index( weapon );
    e.detail = hit ? 1 : 0;
    // Only the avatar's own hit names its technique (already cleaned by swing.h technique_text; bounded again).
    if( hit && attacker.is_avatar() ) {
        e.text = bounded_text( technique );
        e.amount = std::clamp( family, 0, max_technique_family );
    }
    push( std::move( e ) );
}

std::string weakpoint_text( const std::string &id )
{
    if( id.empty() || id.size() > max_weakpoint_id || ( id[0] >= '0' && id[0] <= '9' ) ) {
        return std::string();
    }
    for( const char c : id ) {
        if( !( ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' ) || ( c >= '0' && c <= '9' ) || c == '_' ) ) {
            return std::string();
        }
    }
    return id;
}

void on_damage( const Creature &target, const Creature *source, const std::string &body_part, int amount,
                const dealt_damage_instance &dealt, const weakpoint *wp )
{
    if( !player_sees( target ) ) {
        return;
    }
    // The damage type that did the most.
    std::string worst;
    int most = 0;
    for( const auto &[type, dam] : dealt.dealt_dams ) {
        if( dam > most ) {
            most = dam;
            worst = type.str();
        }
    }
    event e;
    e.kind = event_kind::damage;
    e.uid = creature_uid( target );
    // who did it, looked up now: never an unseen attacker's uid
    e.other = source != nullptr && player_sees( *source ) ? creature_uid( *source ) : 0;
    e.pos = to_ui_point( target.pos_abs() );
    e.amount = amount;
    e.type = intern_id( id_kind::damage_type, worst );
    e.detail = intern_id( id_kind::body_part, body_part );
    if( wp != nullptr && target.is_monster() ) {
        e.text = weakpoint_text( wp->id );   // the weak point hit (a monster's head, eye, leg)
    }
    push( std::move( e ) );
}

namespace
{
thread_local std::string shot_ammo;
thread_local int shot_hand = 0;
} // namespace

shot_hand_scope::shot_hand_scope( int hand ) : prev( shot_hand )
{
    shot_hand = hand == 1 || hand == 2 ? hand : 0;
}

shot_hand_scope::~shot_hand_scope()
{
    shot_hand = prev;
}

shot_ammo_scope::shot_ammo_scope( const std::string &itype ) : prev( shot_ammo )
{
    shot_ammo = itype;
}

shot_ammo_scope::~shot_ammo_scope()
{
    shot_ammo = prev;
}

void on_projectile( const map &here, const Creature *shooter, const std::vector<tripoint_bub_ms> &path,
                    const tripoint_bub_ms &end, const Creature *hit, const std::string &thrown )
{
    if( &here != &get_map() ) {
        return;   // a projectile on another loaded map (overlapping maps aren't handled by CDDA either)
    }
    event e;
    e.kind = event_kind::projectile;
    // the round's first projectile only (taken even when unseen, so no later pellet or shot carries it)
    e.amount = std::exchange( shot_hand, 0 );
    bool seen = ( shooter != nullptr && player_sees( *shooter ) ) || ( hit != nullptr && player_sees( *hit ) );
    for( const tripoint_bub_ms &p : path ) {
        if( e.path.size() >= max_projectile_path ) {
            break;
        }
        seen = seen || player_sees( p );
        e.path.push_back( abs_of( p ) );
        if( p == end ) {
            break;
        }
    }
    if( !seen ) {
        return;
    }
    e.uid = shooter != nullptr ? creature_uid( *shooter ) : 0;
    e.other = hit != nullptr ? creature_uid( *hit ) : 0;
    e.pos = abs_of( end );
    e.type = thrown.empty() ? 0 : item_index( thrown );
    e.detail = shot_ammo.empty() ? 0 : item_index( shot_ammo );
    push( std::move( e ) );
}

namespace
{
thread_local std::string explosion_item;
} // namespace

explosion_item_scope::explosion_item_scope( const std::string &itype ) : prev( explosion_item )
{
    explosion_item = itype;
}

explosion_item_scope::~explosion_item_scope()
{
    explosion_item = prev;
}

std::string current_explosion_item()
{
    return explosion_item;
}

void on_explosion( const tripoint_bub_ms &centre, int radius, const std::vector<tripoint_bub_ms> &area,
                   const std::string &kind )
{
    event e;
    e.kind = event_kind::explosion;
    bool seen = player_sees( centre );
    for( const tripoint_bub_ms &p : area ) {
        if( e.path.size() >= max_explosion_area ) {
            break;
        }
        seen = seen || player_sees( p );
        radius = std::max( radius, rl_dist( centre, p ) );
        e.path.push_back( abs_of( p ) );
    }
    if( !seen ) {
        return;
    }
    e.pos = abs_of( centre );
    e.amount = radius;
    const std::string name = bounded_text( kind );
    e.type = intern_id( id_kind::explosion, name );
    e.text = name;
    if( !explosion_item.empty() ) {
        e.detail = intern_id( id_kind::itype, explosion_item );
    }
    push( std::move( e ) );
}

std::string spell_explosion_kind( const std::string &damage_type )
{
    if( damage_type.empty() || damage_type.size() > 32 ) {
        return "spell";
    }
    for( const char c : damage_type ) {
        if( c < 0x21 || c > 0x7e ) { // a high byte is negative or above 0x7e, whatever char's sign
            return "spell";
        }
    }
    return "spell:" + damage_type;
}

void on_death( const Creature &c )
{
    if( !player_sees( c ) ) {
        return;
    }
    event e;
    e.kind = event_kind::death;
    e.uid = creature_uid( c );
    e.pos = to_ui_point( c.pos_abs() );
    if( const monster *m = c.as_monster() ) {
        e.type = intern_id( id_kind::mtype, m->type->id.str() );
    }
    push( std::move( e ) );
}

void on_activity( const Character &ch, const std::string &activity )
{
    if( !player_sees( ch ) ) {
        return;
    }
    event e;
    e.kind = event_kind::anim;
    e.uid = creature_uid( ch );
    e.pos = to_ui_point( ch.pos_abs() );
    e.type = intern_id( id_kind::activity, activity );
    push( std::move( e ) );
}

void on_turn_end()
{
    event e;
    e.kind = event_kind::turn_end;
    push( std::move( e ) );
}

void on_item_result( uint64_t item_uid, uint32_t tag, bool done, const std::string &why )
{
    event e;
    e.kind = event_kind::item_result;
    e.uid = item_uid;
    e.detail = tag;
    e.amount = done ? 1 : 0;
    // Plain text, as the message event's: item names carry color tags.
    e.text = bounded_text( strip_color_tags( why ) );
    push( std::move( e ) );
}

void on_work_result( uint64_t vehicle_uid, uint32_t tag, bool done, const std::string &why )
{
    event e;
    e.kind = event_kind::work_result;
    e.uid = vehicle_uid;
    e.detail = tag;
    e.amount = done ? 1 : 0;
    e.text = bounded_text( strip_color_tags( why ) );
    push( std::move( e ) );
}

void on_map_result( const ui_point &cell, uint32_t tag, bool done, const std::string &why )
{
    event e;
    e.kind = event_kind::map_result;
    e.pos = cell;
    e.detail = tag;
    e.amount = done ? 1 : 0;
    e.text = bounded_text( why );
    push( std::move( e ) );
}

void on_misfire( const Character &shooter, const item &gun )
{
    if( !player_sees( shooter ) ) {
        return;
    }
    event e;
    e.kind = event_kind::misfire;
    e.uid = creature_uid( shooter );
    e.pos = to_ui_point( shooter.pos_abs() );
    e.type = item_index( gun.typeId().str() );
    e.detail = jam_of( gun ).is_null() ? 1 : 2;
    push( std::move( e ) );
}

void on_lightning()
{
    event e;
    e.kind = event_kind::lightning;
    e.pos = to_ui_point( get_avatar().pos_abs() );
    push( std::move( e ) );
}

} // namespace fp3d
