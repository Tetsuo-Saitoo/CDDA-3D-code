#include "fp3d/bridge.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <map>
#include <mutex>

#include "calendar.h"
#include "fp3d/cooking.h"
#include "fp3d/overmap_read.h"
#include "fp3d/snapshot.h"
#include "fp3d/vehicle_work.h"
#include "map_scale_constants.h"

namespace fp3d
{
namespace
{
// A queued main-loop action; item actions carry their details and go out as `fp3d_item`.
struct queued_action {
    std::string action;
    std::optional<item_action> item;
    std::optional<stairs_action> stairs;
    std::optional<ui_point> square;      // queue_action_at
    std::optional<vehicle_work_action> work;
};

// A query waiting for the sim: a recipe query (L9), a character query (G4), a vehicle-work query (C6) or an
// overmap query (G5).
enum class query_kind : uint8_t { recipe, character, vehicle_work, overmap };
struct recipe_query {
    uint64_t id = 0;
    query_kind kind = query_kind::recipe;
    item_ref container;
    ui_point pos;
    uint64_t vehicle = 0;                // vehicle_work: the snapshot's vehicle uid
    int part = -1;                       // vehicle_work: a row of its parts, -1 none
    bool install = false;                // vehicle_work: the install list for a square instead
    int mount_x = 0;
    int mount_y = 0;
    uint32_t vpart = 0;                  // vehicle_work, install: the type picked, 0 none
    bool path = false;                   // overmap: also the avatar's travel path (the page's origin is `pos`)
};

// A query's result waiting to be taken.
struct query_result {
    uint64_t id = 0;
    query_kind kind = query_kind::recipe;
    std::string text;
};
// How many untaken results a kind keeps. Each kind has its own share of max_query_results, so the results of one
// kind never take the place of another's.
constexpr size_t kept_results( query_kind kind )
{
    return kind == query_kind::recipe ? 8 : 4;
}
static_assert( kept_results( query_kind::recipe ) + kept_results( query_kind::character ) +
               kept_results( query_kind::vehicle_work ) + kept_results( query_kind::overmap ) ==
               max_query_results, "the kinds' shares add up" );

// Thrown by ask() when CDDA code run by a query wants to ask the client something (a debug popup): queries
// never prompt. Not a std::exception, so CDDA's handlers let it unwind to run_queries().
struct query_prompt {};

struct channel {
    std::mutex m;
    std::condition_variable cv;
    std::optional<ui_request> pending;
    std::optional<ui_answer> reply;
    uint64_t next_id = 1;
    bool shut_down = false;
    std::function<void()> before_ask;
    std::function<void()> running;       // set_running_hook
    std::deque<queued_action> actions;   // queued main-loop actions (block B5)
    std::optional<item_action> item_now; // the item action last answered as `fp3d_item`, until the sim takes it
    std::optional<stairs_action> stairs_now; // ... and the stairs action answered as `fp3d_stairs`
    std::optional<vehicle_work_action> work_now; // ... and the one answered as `fp3d_vehicle_work`
    std::deque<map_command> map_commands;    // queued notes (G5), answered like a job
    std::optional<map_command> map_now;  // ... and the one answered as `fp3d_map`
    std::optional<ui_point> square_now;  // the square the action last answered was queued with, until the sim
                                         // takes it or the main loop waits again
    bool save_wanted = false;            // request_save() until the sim takes it
    bool job_wanted = false;             // want_job() until the main loop takes it
    bool save_if_changed = false;
    save_status saves;
    clock_state clock;
    // Wall time the current game turn started; real time ends it turn_length() later.
    std::chrono::steady_clock::time_point turn_start = std::chrono::steady_clock::now();
    std::deque<recipe_query> queries;    // posted, not run yet (L9)
    std::deque<query_result> query_results;   // run, not taken yet
    uint64_t next_query_id = 1;
};

channel &chan()
{
    static channel c;
    return c;
}

std::atomic<bool> bridge_active{ false };
std::atomic<bool> interrupt_requested{ false };
thread_local bool next_timed = false;
thread_local bool hook_timed = false;
// Sim thread: when the before-ask or the running hook last finished (set_running_hook).
thread_local std::chrono::steady_clock::time_point hook_done;
// Sim thread: one of the two hooks is running. A request asked from inside it (CDDA's debug message prompt, say)
// gets no hook of its own: the hook's work, a snapshot, is under way and would be done a second time inside itself.
thread_local bool in_hook = false;
thread_local bool in_query = false;
std::mutex poll_mutex;
std::map<std::string, uint64_t> poll_counts;
int idle_polls = 0;              // polls since the last request, in the game turn idle_poll_turn
int64_t idle_poll_turn = -1;
// Answer coordinates feed CDDA's int point maths (absolute -> bubble); keep them far from overflow.
constexpr int max_answer_coord = 1 << 28;

bool coord_ok( int v )
{
    return v >= -max_answer_coord && v <= max_answer_coord;
}

std::chrono::steady_clock::duration turn_length( double timescale )
{
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(
               std::chrono::duration<double, std::milli>( 1000.0 / timescale ) );
}

// Sim side, with `lk` holding c.m: runs the queries pending now one by one, the lock released while CDDA code
// runs. One posted meanwhile waits for the next call, so a call runs max_pending_queries at most and the caller
// looks at everything else it waits for in between. Returns with the lock held; stops early on shutdown (the
// caller then unwinds).
void run_queries( channel &c, std::unique_lock<std::mutex> &lk )
{
    for( size_t left = c.queries.size(); left > 0 && !c.queries.empty() && !c.shut_down; left-- ) {
        const recipe_query q = c.queries.front();
        c.queries.pop_front();
        lk.unlock();
        const auto failed = [&q]( const std::string & error ) {
            return q.kind == query_kind::overmap ? overmap_query_error_json( q.id, error ) :
                   q.kind == query_kind::character ? character_query_error_json( q.id, error ) :
                   q.kind == query_kind::vehicle_work ? vehicle_work_query_error_json( q.id, error, q.vehicle ) :
                   recipe_query_error_json( q.id, q.container.uid, error );
        };
        std::string result;
        {
            struct query_scope {
                query_scope() {
                    in_query = true;
                }
                ~query_scope() {
                    in_query = false;
                }
            } scope;
            try {
                result = q.kind == query_kind::overmap ?
                         run_overmap_query( q.id, q.pos.x, q.pos.y, q.pos.z, q.path, max_query_result_bytes ) :
                         q.kind == query_kind::character ? run_character_query( q.id, max_query_result_bytes ) :
                         q.kind == query_kind::vehicle_work ? ( q.install ?
                                 run_vehicle_install_query( q.id, q.vehicle, q.mount_x, q.mount_y, q.vpart,
                                         max_query_result_bytes ) :
                                 run_vehicle_work_query( q.id, q.vehicle, q.part, max_query_result_bytes ) ) :
                         run_recipe_query( q.id, q.container, q.pos );
            } catch( const query_prompt & ) {
                result = failed( "internal" );
            } catch( const std::exception & ) {
                result = failed( "internal" );
            }
        }
        if( result.size() > max_query_result_bytes ) {
            result = failed( "too large" );
        }
        lk.lock();
        size_t kept = 0;
        for( const query_result &r : c.query_results ) {
            kept += r.kind == q.kind ? 1 : 0;
        }
        for( auto it = c.query_results.begin(); kept >= kept_results( q.kind ) && it != c.query_results.end(); ) {
            if( it->kind == q.kind ) {
                it = c.query_results.erase( it );
                kept--;
            } else {
                ++it;
            }
        }
        c.query_results.push_back( query_result{ q.id, q.kind, std::move( result ) } );
        c.cv.notify_all();
    }
}
} // namespace

const char *kind_name( request_kind k )
{
    switch( k ) {
        case request_kind::key:
            return "key";
        case request_kind::menu:
            return "menu";
        case request_kind::popup:
            return "popup";
        case request_kind::string:
            return "string";
        case request_kind::item_select:
            return "item_select";
        case request_kind::item_multi:
            return "item_multi";
        case request_kind::direction:
            return "direction";
        case request_kind::chargen:
            return "chargen";
        case request_kind::world_setup:
            return "world_setup";
        case request_kind::target:
            return "target";
        case request_kind::shot:
            return "shot";
        case request_kind::swing:
            return "swing";
        case request_kind::number:
            return "number";
    }
    return "?";
}

bool active()
{
    return bridge_active.load( std::memory_order_relaxed );
}

void set_active( bool on )
{
    bridge_active.store( on );
}

bool action_allowed( const std::string &context, const std::string &action, bool debug_menu )
{
    if( context != "DEFAULTMODE" ) {
        return true;
    }
    static const char *const allowed[] = {
        "UP", "RIGHTUP", "RIGHT", "RIGHTDOWN", "DOWN", "LEFTDOWN", "LEFT", "LEFTUP", "LEVEL_UP", "LEVEL_DOWN",
        "pause", "toggle_run", "toggle_crouch",
        "open", "close", "smash", "examine", "pickup", "grab", "butcher", "look", "peek", "control_vehicle",
        "inventory", "apply", "wear", "take_off", "eat", "read", "wield", "reload_weapon", "unload", "throw",
        "fire", "drop",
        "wait", "sleep", "safemode", "save", "SUICIDE"
    };
    if( action.rfind( "fp3d_", 0 ) == 0 ) {
        return true;
    }
    if( action == "debug" ) {
        return debug_menu;
    }
    return std::any_of( std::begin( allowed ), std::end( allowed ), [&action]( const char *name ) {
        return action == name;
    } );
}

void note_poll( const std::string &where )
{
    std::lock_guard<std::mutex> lk( poll_mutex );
    // bounded: one counter per distinct place, and places are a small fixed set of contexts
    if( poll_counts.size() < 256 || poll_counts.count( where ) ) {
        poll_counts[where]++;
    }
}

poll_verdict idle_poll( int64_t turn )
{
    std::lock_guard<std::mutex> lk( poll_mutex );
    if( turn != idle_poll_turn ) {
        idle_poll_turn = turn;
        idle_polls = 0;
    }
    idle_polls++;
    if( idle_polls >= 4 * max_idle_polls ) {
        idle_polls = 0;
        return poll_verdict::ask;
    }
    return idle_polls % max_idle_polls == 0 ? poll_verdict::close : poll_verdict::go_on;
}

std::string poll_report()
{
    std::lock_guard<std::mutex> lk( poll_mutex );
    std::string out;
    for( const auto &[where, n] : poll_counts ) {
        out += where + "=" + std::to_string( n ) + " ";
    }
    return out.empty() ? "none" : out;
}

void set_before_ask_hook( std::function<void()> hook )
{
    std::lock_guard<std::mutex> lk( chan().m );
    chan().before_ask = std::move( hook );
}

void set_running_hook( std::function<void()> hook )
{
    std::lock_guard<std::mutex> lk( chan().m );
    chan().running = std::move( hook );
}

void set_next_timed()
{
    next_timed = true;
}

bool next_is_timed()
{
    return next_timed;
}

bool in_timed_hook()
{
    return hook_timed;
}

ui_answer ask( ui_request req )
{
    if( in_query ) {
        throw query_prompt();
    }
    if( req.pellets.size() > max_shot_pellets ) {
        req.pellets.resize( max_shot_pellets );
    }
    {
        // A request: the count of idle polls starts again (idle_poll).
        std::lock_guard<std::mutex> lk( poll_mutex );
        idle_polls = 0;
    }
    channel &c = chan();
    std::function<void()> hook;
    {
        std::lock_guard<std::mutex> lk( c.m );
        if( c.shut_down ) {
            throw shutdown_signal();
        }
        hook = c.before_ask;
    }
    // Taken before the hook, so a request asked inside it isn't posted as the main loop's.
    const bool timed = std::exchange( next_timed, false );
    // Not again from a request asked inside a hook, this one or the running one (in_hook). A shot request
    // skips it too: the client flies the shot against the figures it already shows, and a burst asks once per
    // round while the game waits. So does a swing request (the strike lands on what the client shows).
    if( hook && !in_hook && req.kind != request_kind::shot && req.kind != request_kind::swing ) {
        in_hook = true;
        hook_timed = timed;
        try {
            hook();
        } catch( ... ) {
            in_hook = false;
            hook_timed = false;
            throw;
        }
        in_hook = false;
        hook_timed = false;
        hook_done = std::chrono::steady_clock::now();
    }
    req.timed = timed;
    req.turn = to_turns<int64_t>( calendar::turn - calendar::turn_zero );
    if( req.candidates.size() > max_candidates ) {
        req.candidates.resize( max_candidates );
    }
    std::unique_lock<std::mutex> lk( c.m );
    if( timed ) {
        run_queries( c, lk );   // the main loop answers recipe queries before it waits
    }
    req.id = c.next_id++;
    const request_kind kind = req.kind;
    req.paused = c.clock.paused;
    req.pause_reason = c.clock.pause_reason;
    const uint64_t id = req.id;
    c.reply.reset();
    c.item_now.reset();   // only the answer to this request may carry one (a client can't send `fp3d_item` itself)
    c.stairs_now.reset();
    c.work_now.reset();
    c.map_now.reset();
    if( timed ) {
        // The main loop waits for input again: what an interrupt or a queued square was meant for has ended.
        interrupt_requested.store( false );
        c.square_now.reset();
    }
    c.pending = std::move( req );
    c.cv.notify_all();
    bool expired = false;
    for( ;; ) {
        if( c.shut_down ) {
            c.pending.reset();
            throw shutdown_signal();
        }
        if( c.reply && c.reply->id == id ) {
            break;
        }
        // A save goes first and doesn't wait for pause to end; the sim asks again afterwards.
        if( timed && c.save_wanted ) {
            ui_answer save;
            save.id = id;
            save.action = save_action;
            save.queued = true;
            c.reply = std::move( save );
            break;
        }
        // Cheats and the test kit (cheats.h), like a save: in the main loop, also while paused.
        if( timed && c.job_wanted ) {
            c.job_wanted = false;
            ui_answer job;
            job.id = id;
            job.action = job_action;
            job.queued = true;
            c.reply = std::move( job );
            break;
        }
        // The map's notes, like a job: in the main loop, also while paused; one command an answer.
        if( timed && !c.map_commands.empty() ) {
            ui_answer map;
            map.id = id;
            map.action = map_action_name;
            map.queued = true;
            c.map_now = std::move( c.map_commands.front() );
            c.map_commands.pop_front();
            c.reply = std::move( map );
            break;
        }
        // Checked under the same lock that posted the request, so a client never sees it as waiting while
        // a queued action is about to answer it.
        if( timed && !c.actions.empty() && !c.clock.paused ) {
            ui_answer queued;
            queued.id = id;
            queued.action = std::move( c.actions.front().action );
            c.item_now = std::move( c.actions.front().item );
            c.stairs_now = std::move( c.actions.front().stairs );
            c.work_now = std::move( c.actions.front().work );
            c.square_now = std::move( c.actions.front().square );
            queued.queued = true;
            c.actions.pop_front();
            c.reply = std::move( queued );
            break;
        }
        // Re-evaluated on every wake-up: the client may switch mode, timescale or pause meanwhile.
        std::optional<std::chrono::steady_clock::time_point> deadline;
        if( timed && c.clock.mode == clock_mode::real_time && !c.clock.paused ) {
            deadline = c.turn_start + turn_length( c.clock.timescale );
            if( std::chrono::steady_clock::now() >= *deadline ) {
                expired = true;
                break;
            }
        }
        // Queries posted while the main loop waits (paused too); then everything is checked again, the turn's
        // end included.
        if( timed && !c.queries.empty() ) {
            run_queries( c, lk );
            continue;
        }
        if( deadline ) {
            c.cv.wait_until( lk, *deadline );
        } else {
            c.cv.wait( lk );
        }
    }
    c.pending.reset();
    if( expired ) {
        // A late answer to this id is ignored by answer(); the client re-sends it to the next request.
        c.reply.reset();
        ui_answer a;
        a.id = id;
        a.timed_out = true;
        return a;
    }
    ui_answer a = std::move( *c.reply );
    c.reply.reset();
    a.timed_out = false;
    a.text = sanitize_text( a.text, kind == request_kind::chargen || kind == request_kind::world_setup ? max_answer_json : max_answer_text );
    a.action = sanitize_text( a.action, 128 );
    if( kind != request_kind::number ) {
        a.number.reset();
    }
    if( a.picks.size() > max_answer_picks ) {
        a.picks.resize( max_answer_picks );
    }
    if( a.pos && !( coord_ok( a.pos->x ) && coord_ok( a.pos->y ) && coord_ok( a.pos->z ) ) ) {
        a.pos.reset();
    }
    // A client shot only answers a target, shot or swing request, lands somewhere real, has a finite quality and
    // names a short id. Only a target answer can ask for shot requests (`fly`); a swing answer has no pellets.
    if( a.shot && ( ( kind != request_kind::target && kind != request_kind::shot && kind != request_kind::swing ) ||
                    !( coord_ok( a.shot->end.x ) && coord_ok( a.shot->end.y ) && coord_ok( a.shot->end.z ) ) ||
                    !std::isfinite( a.shot->quality ) ) ) {
        a.shot.reset();
    }
    if( a.shot ) {
        a.shot->part = sanitize_text( a.shot->part, 64 );
        // Not a number is not a quality: the worst one.
        a.shot->quality = std::isfinite( a.shot->quality ) ? std::clamp( a.shot->quality, 0.0f, 0.99f ) : 0.99f;
        a.shot->fly = a.shot->fly && kind == request_kind::target;
        if( kind == request_kind::swing ) {
            a.shot->pellets.clear();
        }
        // Pellets as the shot itself: at most max_shot_pellets, each somewhere real with a usable quality.
        if( a.shot->pellets.size() > max_shot_pellets ) {
            a.shot->pellets.resize( max_shot_pellets );
        }
        for( std::optional<pellet_answer> &p : a.shot->pellets ) {
            if( p && !( coord_ok( p->end.x ) && coord_ok( p->end.y ) && coord_ok( p->end.z ) ) ) {
                p.reset();
            }
            if( p ) {
                p->part = sanitize_text( p->part, 64 );
                p->quality = std::isfinite( p->quality ) ? std::clamp( p->quality, 0.0f, 0.99f ) : 0.99f;
            }
        }
    }
    return a;
}

std::optional<ui_request> wait_request( int timeout_ms, uint64_t newer_than )
{
    channel &c = chan();
    std::unique_lock<std::mutex> lk( c.m );
    c.cv.wait_for( lk, std::chrono::milliseconds( static_cast<int64_t>( timeout_ms ) * slow_build ), [&] {
        return c.shut_down || ( c.pending && !c.reply && c.pending->id > newer_than );
    } );
    if( c.shut_down || !c.pending || c.reply || c.pending->id <= newer_than ) {
        return std::nullopt;
    }
    return c.pending;
}

clock_state get_clock()
{
    std::lock_guard<std::mutex> lk( chan().m );
    return chan().clock;
}

void set_clock_mode( clock_mode m )
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    c.clock.mode = m;
    c.turn_start = std::chrono::steady_clock::now();
    c.cv.notify_all();
}

void set_timescale( double scale )
{
    if( !( scale == scale ) ) {
        scale = 1.0;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    c.clock.timescale = std::clamp( scale, min_timescale, max_timescale );
    c.cv.notify_all();
}

void set_paused( bool paused )
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.clock.paused && !paused ) {
        // A resumed turn gets its full length.
        c.turn_start = std::chrono::steady_clock::now();
    }
    c.clock.paused = paused;
    c.clock.pause_reason.clear();
    c.cv.notify_all();
}

void auto_pause( const std::string &reason )
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.clock.mode != clock_mode::real_time || c.clock.paused ) {
        return;
    }
    c.clock.paused = true;
    c.clock.pause_reason = sanitize_text( reason, 128 );
    c.actions.clear();   // don't walk on into what made us stop
    c.cv.notify_all();
}

bool want_job()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down ) {
        return false;
    }
    c.job_wanted = true;
    c.cv.notify_all();
    return true;
}

void set_auto_pause_hostiles( bool on )
{
    std::lock_guard<std::mutex> lk( chan().m );
    chan().clock.auto_pause_hostiles = on;
}

void hostile_spotted()
{
    bool on = false;
    {
        std::lock_guard<std::mutex> lk( chan().m );
        on = chan().clock.auto_pause_hostiles;
    }
    if( on ) {
        auto_pause( "hostile spotted" );
    }
}

static bool queue_plain_action( const std::string &action, const std::optional<ui_point> &square )
{
    // The bridge's own answers (a save, cheats) only come from the bridge: checked on exactly what is queued.
    std::string name = sanitize_text( action, 128 );
    if( name == save_action || name == job_action || name == item_action_name || name == stairs_action_name ||
        name == vehicle_work_action_name || name == map_action_name ) {
        return false;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.actions.size() >= max_queued_actions ) {
        return false;
    }
    c.actions.push_back( queued_action{ std::move( name ), std::nullopt, std::nullopt, square, std::nullopt } );
    c.cv.notify_all();
    return true;
}

bool queue_action( const std::string &action )
{
    return queue_plain_action( action, std::nullopt );
}

bool queue_action_at( const std::string &action, const ui_point &square )
{
    if( !coord_ok( square.x ) || !coord_ok( square.y ) || square.z < -OVERMAP_DEPTH || square.z > OVERMAP_HEIGHT ) {
        return false;
    }
    return queue_plain_action( action, square );
}

std::optional<ui_point> take_action_square()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    std::optional<ui_point> sq = std::move( c.square_now );
    c.square_now.reset();
    return sq;
}

bool queue_item_action( const item_action &a )
{
    const auto ref_ok = []( const item_ref & r ) {
        return r.uid >= 1 && r.uid <= max_item_uid && r.type >= 1 && r.type < ( 1u << 24 );
    };
    const bool op_ok = a.op == item_op::take || a.op == item_op::put || a.op == item_op::drop ||
                       a.op == item_op::unload || a.op == item_op::reload || a.op == item_op::clear ||
                       a.op == item_op::throw_ || a.op == item_op::pour || a.op == item_op::place ||
                       a.op == item_op::spot || a.op == item_op::hold || a.op == item_op::consume ||
                       a.op == item_op::cook || a.op == item_op::light || a.op == item_op::extinguish ||
                       a.op == item_op::mod_add || a.op == item_op::mod_remove || a.op == item_op::gun_mode;
    // gun_mode: a mode id of printable ASCII (CDDA's ids, a gunmod's with a space); every other op: none.
    const bool mode_chars_ok = std::all_of( a.mode.begin(), a.mode.end(), []( char ch ) {
        return ch >= 0x20 && ch < 0x7f;
    } );
    const bool mode_ok = a.op == item_op::gun_mode ? !a.mode.empty() && a.mode.size() <= max_gun_mode_id_bytes &&
                         mode_chars_ok : a.mode.empty();
    // light: the firestarter, or none at all (uid 0, type 0). extinguish: none. Every other op: a whole ref.
    const bool no_item = a.item.uid == 0 && a.item.type == 0;
    const bool item_ok = a.op == item_op::extinguish ? no_item :
                         a.op == item_op::light ? no_item || ref_ok( a.item ) : ref_ok( a.item );
    // cook: a plain recipe id (printable ASCII, no spaces or quotes) and a batch in range; every other op: neither.
    const bool recipe_chars_ok = std::all_of( a.recipe.begin(), a.recipe.end(), []( char ch ) {
        return ch > 0x20 && ch < 0x7f && ch != '"' && ch != '\\';
    } );
    const bool cook_ok = a.op == item_op::cook ?
                         !a.recipe.empty() && a.recipe.size() <= max_cook_recipe_bytes && recipe_chars_ok &&
                         a.batch >= 1 && a.batch <= max_cook_batch :
                         a.recipe.empty() && a.batch == 1;
    const bool hand_ok = a.hand == item_hand::pack || a.hand == item_hand::main || a.hand == item_hand::off;
    // consume: optionally a body part id (letters, digits, _); every other op: none.
    const bool part_chars_ok = std::all_of( a.part.begin(), a.part.end(), []( char ch ) {
        return ( ch >= 'a' && ch <= 'z' ) || ( ch >= 'A' && ch <= 'Z' ) || ( ch >= '0' && ch <= '9' ) || ch == '_';
    } );
    const bool part_ok = a.part.empty() ||
                         ( a.op == item_op::consume && a.part.size() <= max_item_part_bytes && part_chars_ok );
    // mod_add: optionally the vise the gun is clamped in, a whole handle; every other op: none.
    const bool vise_ok = ( a.vise.uid == 0 && a.vise.type == 0 ) || ( a.op == item_op::mod_add && ref_ok( a.vise ) );
    // drop: optionally into the cargo space on the square, then without a spot, pose or shelf; every other op: no.
    const bool cargo_ok = !a.cargo || ( a.op == item_op::drop && !a.has_spot && !a.has_pose && !a.has_shelf );
    // pour: exactly one target. Into a container: a whole ref, and no square (pos left at 0, 0, 0). Onto a square:
    // no container at all (uid 0, type 0) and no pocket.
    const bool no_container = a.container.uid == 0 && a.container.type == 0;
    const bool no_pos = a.pos.x == 0 && a.pos.y == 0 && a.pos.z == 0;
    const bool pour_ok = a.op != item_op::pour ||
                         ( no_container ? a.pocket == -1 : ref_ok( a.container ) && no_pos );
    if( !op_ok || !mode_ok || !cook_ok || !part_ok || !hand_ok || !item_ok || !coord_ok( a.pos.x ) || !coord_ok( a.pos.y ) ||
        !coord_ok( a.pos.z ) || a.pocket < -1 || a.pocket > max_item_pocket || !pour_ok || !vise_ok || !cargo_ok ||
        ( ( a.op == item_op::put || a.op == item_op::reload || a.op == item_op::mod_add ||
            a.op == item_op::mod_remove ) && !ref_ok( a.container ) ) ||
        ( a.op == item_op::take && !no_container && !ref_ok( a.container ) ) ||
        ( a.has_spot && ( a.spot_x >= spot_scale || a.spot_y >= spot_scale ) ) ||
        !coord_ok( a.to.x ) || !coord_ok( a.to.y ) || !coord_ok( a.to.z ) ||
        ( a.has_pose && ( !a.has_spot || a.yaw > max_item_yaw ) ) ||
        ( a.has_shelf && ( !a.has_spot || a.shelf > max_item_shelf ) ) || a.tag > max_item_tag ||
        ( a.op == item_op::spot && !a.has_spot ) || ( a.op == item_op::hold && a.hand == item_hand::pack ) ) {
        return false;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.actions.size() >= max_queued_actions ) {
        return false;
    }
    c.actions.push_back( queued_action{ item_action_name, a, std::nullopt, std::nullopt, std::nullopt } );
    c.cv.notify_all();
    return true;
}

std::optional<item_action> take_item_action()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    std::optional<item_action> a = std::move( c.item_now );
    c.item_now.reset();
    return a;
}

bool queue_stairs_action( const stairs_action &a )
{
    if( ( a.dir != 1 && a.dir != -1 ) || !coord_ok( a.pos.x ) || !coord_ok( a.pos.y ) ||
        a.pos.z < -OVERMAP_DEPTH || a.pos.z > OVERMAP_HEIGHT ) {
        return false;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.actions.size() >= max_queued_actions ) {
        return false;
    }
    c.actions.push_back( queued_action{ stairs_action_name, std::nullopt, a, std::nullopt, std::nullopt } );
    c.cv.notify_all();
    return true;
}

std::optional<stairs_action> take_stairs_action()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    std::optional<stairs_action> a = std::move( c.stairs_now );
    c.stairs_now.reset();
    return a;
}

bool queue_vehicle_work_action( const vehicle_work_action &a )
{
    // Install names a square and a type and no part row; the others name a part by its row.
    const bool install = a.cmd == 'i';
    if( a.vehicle < 1 || a.vehicle > max_item_uid ||
        ( install ? a.part != -1 : a.part < 0 || a.part > max_work_part_row ) ||
        a.vpart < 1 || a.vpart > max_work_vpart || a.mount_x < -max_work_mount || a.mount_x > max_work_mount ||
        a.mount_y < -max_work_mount || a.mount_y > max_work_mount ||
        ( a.cmd != 'r' && a.cmd != 'o' && a.cmd != 'm' && a.cmd != 'f' && !install ) ||
        a.tag > max_item_tag ) {
        return false;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.actions.size() >= max_queued_actions ) {
        return false;
    }
    c.actions.push_back( queued_action{ vehicle_work_action_name, std::nullopt, std::nullopt, std::nullopt, a } );
    c.cv.notify_all();
    return true;
}

std::optional<vehicle_work_action> take_vehicle_work_action()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    std::optional<vehicle_work_action> a = std::move( c.work_now );
    c.work_now.reset();
    return a;
}

bool queue_map_command( const map_command &m )
{
    if( !map_command_ok( m ) ) {
        return false;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.map_commands.size() >= max_queued_map_commands ) {
        return false;
    }
    c.map_commands.push_back( m );
    c.cv.notify_all();
    return true;
}

std::optional<map_command> take_map_command()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    std::optional<map_command> m = std::move( c.map_now );
    c.map_now.reset();
    return m;
}

uint64_t post_recipe_query( const item_ref &container, const ui_point &pos )
{
    if( container.uid < 1 || container.uid > max_item_uid || container.type < 1 || container.type >= ( 1u << 24 ) ||
        !coord_ok( pos.x ) || !coord_ok( pos.y ) || !coord_ok( pos.z ) ) {
        return 0;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.queries.size() >= max_pending_queries ) {
        return 0;
    }
    const uint64_t id = c.next_query_id++;
    c.queries.push_back( recipe_query{ id, query_kind::recipe, container, pos } );
    c.cv.notify_all();
    return id;
}

uint64_t post_character_query()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.queries.size() >= max_pending_queries ||
        std::any_of( c.queries.begin(), c.queries.end(), []( const recipe_query & q ) {
        return q.kind == query_kind::character;
    } ) ) {
        return 0;
    }
    const uint64_t id = c.next_query_id++;
    recipe_query q;
    q.id = id;
    q.kind = query_kind::character;
    c.queries.push_back( q );
    c.cv.notify_all();
    return id;
}

uint64_t post_vehicle_work_query( uint64_t vehicle, int part )
{
    vehicle_work_ask ask;
    ask.vehicle = vehicle;
    ask.part = part;
    return post_vehicle_work_query( ask );
}

uint64_t post_vehicle_work_query( const vehicle_work_ask &ask )
{
    const bool square = ask.mount_x != 0 || ask.mount_y != 0 || ask.vpart != 0;
    if( ask.vehicle < 1 || ask.vehicle > max_item_uid || ask.part < -1 || ask.part > max_work_part_row ||
        ( ask.install ? ask.part != -1 : square ) || ask.vpart > max_work_vpart ||
        ask.mount_x < -max_work_mount || ask.mount_x > max_work_mount || ask.mount_y < -max_work_mount ||
        ask.mount_y > max_work_mount ) {
        return 0;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.queries.size() >= max_pending_queries ||
        std::any_of( c.queries.begin(), c.queries.end(), []( const recipe_query & q ) {
        return q.kind == query_kind::vehicle_work;
    } ) ) {
        return 0;
    }
    const uint64_t id = c.next_query_id++;
    recipe_query q;
    q.id = id;
    q.kind = query_kind::vehicle_work;
    q.vehicle = ask.vehicle;
    q.part = ask.part;
    q.install = ask.install;
    q.mount_x = ask.mount_x;
    q.mount_y = ask.mount_y;
    q.vpart = ask.vpart;
    c.queries.push_back( q );
    c.cv.notify_all();
    return id;
}

uint64_t post_overmap_query( const ui_point &origin, bool with_path )
{
    if( !overmap_origin_ok( origin.x, origin.y, origin.z ) ) {
        return 0;
    }
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down || c.queries.size() >= max_pending_queries ||
        std::any_of( c.queries.begin(), c.queries.end(), []( const recipe_query & q ) {
        return q.kind == query_kind::overmap;
    } ) ) {
        return 0;
    }
    const uint64_t id = c.next_query_id++;
    recipe_query q;
    q.id = id;
    q.kind = query_kind::overmap;
    q.pos = origin;
    q.path = with_path;
    c.queries.push_back( q );
    c.cv.notify_all();
    return id;
}

std::optional<std::string> take_query_result( uint64_t id )
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    for( auto it = c.query_results.begin(); it != c.query_results.end(); ++it ) {
        if( it->id == id ) {
            std::string result = std::move( it->text );
            c.query_results.erase( it );
            return result;
        }
    }
    return std::nullopt;
}

size_t pending_queries()
{
    std::lock_guard<std::mutex> lk( chan().m );
    return chan().queries.size();
}

bool request_save( bool only_if_changed )
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( c.shut_down ) {
        return false;
    }
    // A plain request wins over a pending autosave's "only if changed".
    c.save_if_changed = c.save_wanted ? c.save_if_changed && only_if_changed : only_if_changed;
    c.save_wanted = true;
    c.saves.pending = true;
    c.cv.notify_all();
    return true;
}

save_status get_save_status()
{
    std::lock_guard<std::mutex> lk( chan().m );
    return chan().saves;
}

std::optional<bool> take_save_request()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( !c.save_wanted ) {
        return std::nullopt;
    }
    c.save_wanted = false;
    return c.save_if_changed;
}

void note_saved( bool ok )
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    c.saves.done++;
    c.saves.ok = ok;
    c.saves.pending = c.save_wanted;   // asked again while this one ran
}

void clear_actions()
{
    std::lock_guard<std::mutex> lk( chan().m );
    chan().actions.clear();
}

size_t queued_actions()
{
    std::lock_guard<std::mutex> lk( chan().m );
    return chan().actions.size();
}

void pace_turn( bool fast_forward, bool watched )
{
    channel &c = chan();
    // The game runs on by itself: no request comes this turn, so the running hook when it is due.
    if( ( fast_forward || watched ) && std::chrono::steady_clock::now() - hook_done >=
        std::chrono::milliseconds( running_hook_gap_ms ) ) {
        std::function<void()> hook;
        {
            std::lock_guard<std::mutex> lk( c.m );
            hook = c.shut_down ? nullptr : c.running;
        }
        if( hook && !in_hook ) {
            in_hook = true;
            try {
                hook();
            } catch( ... ) {
                in_hook = false;
                throw;
            }
            in_hook = false;
        }
        hook_done = std::chrono::steady_clock::now();
    }
    std::unique_lock<std::mutex> lk( c.m );
    std::optional<std::chrono::steady_clock::time_point> paced_until;
    // Queries also get answered during activities and pauses: those pending now once a turn whatever the clock
    // says, later ones only while this turn still has to wait.
    if( !in_query && !c.queries.empty() && !c.shut_down ) {
        run_queries( c, lk );
    }
    for( ;; ) {
        if( c.shut_down ) {
            throw shutdown_signal();
        }
        const bool asked = !in_query && !c.queries.empty();
        if( c.clock.paused ) {
            if( asked ) {
                run_queries( c, lk );
            } else {
                c.cv.wait( lk );
            }
            continue;
        }
        if( !watched && ( c.clock.mode == clock_mode::turn_based || fast_forward ) ) {
            paced_until.reset();
            break;
        }
        const std::chrono::steady_clock::time_point deadline = c.turn_start + turn_length(
                    c.clock.timescale );
        paced_until = deadline;
        if( std::chrono::steady_clock::now() >= deadline ) {
            break;
        }
        if( asked ) {
            run_queries( c, lk );
            continue;
        }
        c.cv.wait_until( lk, deadline );
    }
    // Chain turns from the deadline so per-turn work doesn't add up to drift, unless the sim fell
    // a whole turn behind (then start fresh instead of rushing to catch up).
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if( paced_until && now - *paced_until < turn_length( c.clock.timescale ) ) {
        c.turn_start = *paced_until;
    } else {
        c.turn_start = now;
    }
}

bool interrupt()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    // Nothing runs while the main loop waits for input (nothing queued to answer it, or paused): an interrupt now
    // would wait for whatever starts next and stop that.
    if( c.pending && c.pending->timed && !c.reply && ( c.actions.empty() || c.clock.paused ) ) {
        return false;
    }
    interrupt_requested.store( true );
    return true;
}

bool take_interrupt()
{
    return interrupt_requested.exchange( false );
}

void answer( ui_answer a )
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    if( !c.pending || c.pending->id != a.id || c.reply ) {
        return;
    }
    a.queued = false;   // the bridge's flag, not the client's
    c.reply = std::move( a );
    c.cv.notify_all();
}

void shutdown()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    c.shut_down = true;
    c.cv.notify_all();
}

bool is_shut_down()
{
    std::lock_guard<std::mutex> lk( chan().m );
    return chan().shut_down;
}

void reset_channel()
{
    channel &c = chan();
    std::lock_guard<std::mutex> lk( c.m );
    c.pending.reset();
    c.reply.reset();
    c.shut_down = false;
    c.before_ask = nullptr;
    c.running = nullptr;
    c.actions.clear();
    c.item_now.reset();
    c.stairs_now.reset();
    c.work_now.reset();
    c.map_commands.clear();
    c.map_now.reset();
    c.square_now.reset();
    c.save_wanted = false;
    c.job_wanted = false;
    c.save_if_changed = false;
    c.saves.pending = false;    // `done` keeps counting
    c.saves.ok = false;
    c.clock = clock_state();
    c.turn_start = std::chrono::steady_clock::now();
    c.queries.clear();
    c.query_results.clear();
    interrupt_requested.store( false );
    c.cv.notify_all();
}

void reset_sim_thread_state()
{
    next_timed = false;
    hook_timed = false;
    in_query = false;
    in_hook = false;
    hook_done = std::chrono::steady_clock::time_point();
}

std::string sanitize_text( const std::string &s, size_t max_len )
{
    std::string out;
    out.reserve( std::min( s.size(), max_len ) );
    for( const char ch : s ) {
        if( out.size() >= max_len ) {
            break;
        }
        const unsigned char u = static_cast<unsigned char>( ch );
        if( u >= 0x20 && u != 0x7f ) {
            out.push_back( ch );
        }
    }
    return out;
}

namespace
{
struct boot_state {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point phase_start = start;
    std::string phase;
    std::string step;
    uint64_t steps = 0;
    std::string last_error;
    uint64_t errors = 0;
};
std::mutex boot_mutex;
boot_state boot;

// sanitize_text to max_boot_text bytes, without a UTF-8 character cut in half at the end.
std::string boot_text( const std::string &s )
{
    std::string out = sanitize_text( s, max_boot_text );
    size_t lead = out.size();
    while( lead > 0 && ( static_cast<unsigned char>( out[lead - 1] ) & 0xC0 ) == 0x80 ) {
        lead--;
    }
    if( lead > 0 ) {
        const unsigned char b = static_cast<unsigned char>( out[lead - 1] );
        const size_t len = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
        if( lead - 1 + len > out.size() ) {
            out.resize( lead - 1 );
        }
    }
    return out;
}

double seconds_between( std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b )
{
    return std::chrono::duration<double>( b - a ).count();
}

void print_line( const std::string &line )
{
    std::fprintf( stdout, "%s\n", line.c_str() );
    std::fflush( stdout );
}
} // namespace

void begin_boot()
{
    std::lock_guard<std::mutex> lk( boot_mutex );
    boot = boot_state();
}

void note_boot_step( const std::string &phase, const std::string &step )
{
    const auto now = std::chrono::steady_clock::now();
    std::string line;
    {
        std::lock_guard<std::mutex> lk( boot_mutex );
        boot.steps++;
        boot.step = boot_text( step );
        std::string p = boot_text( phase );
        if( p != boot.phase ) {
            char buf[64];
            std::snprintf( buf, sizeof( buf ), "fp3d boot %7.1f s: ", seconds_between( boot.start, now ) );
            line = buf + p;
            if( !boot.phase.empty() ) {
                std::snprintf( buf, sizeof( buf ), " (%.1f s)", seconds_between( boot.phase_start, now ) );
                line += "   [after " + boot.phase + buf + "]";
            }
            boot.phase = std::move( p );
            boot.phase_start = now;
        }
    }
    if( !line.empty() ) {
        print_line( line );
    }
}

void note_debug_error( const std::string &text )
{
    std::string t = boot_text( text );
    bool print = false;
    {
        std::lock_guard<std::mutex> lk( boot_mutex );
        boot.errors++;
        print = boot.errors <= max_printed_errors;
        boot.last_error = t;
    }
    if( print ) {
        print_line( "fp3d: CDDA error: " + t );
    }
}

boot_progress latest_boot_progress()
{
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk( boot_mutex );
    boot_progress p;
    p.phase = boot.step.empty() ? boot.phase : boot.phase + ": " + boot.step;
    p.seconds = seconds_between( boot.start, now );
    p.phase_seconds = seconds_between( boot.phase_start, now );
    p.steps = boot.steps;
    p.last_error = boot.last_error;
    p.errors = boot.errors;
    return p;
}

} // namespace fp3d
