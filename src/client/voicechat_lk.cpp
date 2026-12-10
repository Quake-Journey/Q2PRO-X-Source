/*
 * Q2PRO-X Voice: LiveKit integration adapter — real implementation.
 *
 * This is the only C++ compilation unit in the Q2PRO-X tree.
 * It requires 'cpp' in the meson.build project() language list.
 *
 * Phase 1 real-media path: wraps the LiveKit C++ SDK (built from source in
 * deps/lk-sdk-build) behind a pure-C interface (voicechat_lk.h).  All C++
 * types stay inside this unit; voicechat.c sees only C.
 *
 * Threading:
 *  - vc_lk_connect() spawns a worker thread that calls Room::Connect()
 *    (blocking FFI call) and then fires on_connected / on_disconnected.
 *  - RoomDelegate callbacks enqueue values from the SDK thread.
 *  - vc_lk_frame() delivers all C callbacks on the game thread.
 *  - setOnAudioFrameCallback fires on the SDK's subscription thread.
 *  - vc_lk_publish_audio() is called from the client frame thread.
 */

#include "voicechat_lk.h"

#include <livekit/livekit.h>
#include <livekit/room.h>
#include <livekit/room_delegate.h>
#include <livekit/room_event_types.h>
#include <livekit/audio_source.h>
#include <livekit/audio_frame.h>
#include <livekit/local_participant.h>
#include <livekit/local_audio_track.h>
#include <livekit/participant.h>
#include <livekit/track.h>

#include <atomic>
#include <cstring>
#include <functional>
#include <future>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <deque>
#include <algorithm>

namespace {

vc_lk_callbacks_t                     s_cb;
std::shared_ptr<livekit::Room>        s_room;
std::shared_ptr<livekit::AudioSource> s_audio_source;
/* ONE CONNECT ATTEMPT = ONE OBJECT.  The thread handle and its completion
 * flag live together and are owned by the attempt itself: the worker lambda
 * captures its own attempt and completes ONLY that object.  A shared
 * done-flag let a detached predecessor mark its SUCCESSOR as finished, which
 * turned the bounded shutdown into an unbounded join of a still-connecting
 * thread (Codex B3, 2026-08-06). */
struct vc_attempt_t {
    std::thread       th;
    std::atomic<bool> done{false};
};
std::atomic<unsigned>               s_jobs{0};
std::shared_ptr<vc_attempt_t>         s_attempt;    /* current; main thread */

/* Generation fence.  Every connect attempt gets a new generation; every
 * teardown bumps the generation again.  A callback (adapter thread lambda,
 * audio-frame lambda) is live only while its captured generation equals the
 * current one, so a stale attempt or a dying session can never mutate the
 * C-side state of the active one (research 2026-08-04 §3.7).  The delegate
 * receives Room& — it is fenced by the active-room pointer instead. */
std::atomic<uint64_t>                 s_generation{0};
std::atomic<livekit::Room *>          s_active_room{nullptr};

/* Rooms whose confirmed leave timed out.  They are parked here still holding
 * their FFI handle so the final livekit::shutdown() dispose pass can close
 * them with ClientInitiated as the bounded fallback (never an empty
 * registry). */
std::mutex                                        s_zombies_mtx;
std::vector<std::shared_ptr<livekit::Room>>       s_zombie_rooms;
std::vector<std::shared_ptr<livekit::AudioSource>> s_zombie_sources;

std::mutex                            s_speakers_mtx;
std::unordered_set<std::string>       s_active_speakers;

constexpr int VC_SAMPLE_RATE = 48000;
constexpr int VC_CHANNELS    = 1;
constexpr int VC_DISCONNECT_ACK_MS   = 2000;  /* bounded confirmed-leave wait */
constexpr int VC_CONNECT_JOIN_MS     = 3000;  /* bounded exit join of the connect thread */

bool lk_gen_live(uint64_t gen)
{
    return s_generation.load(std::memory_order_acquire) == gen;
}

/* Spawn a new CURRENT attempt running body().  A finished predecessor is
 * joined; an unfinished one is detached - it owns itself through the
 * shared_ptr its lambda captured and can only ever complete ITS OWN flag. */
std::shared_ptr<vc_attempt_t> lk_attempt_spawn(std::function<void()> body)
{
    if (s_attempt) {
        if (s_attempt->done.load(std::memory_order_acquire)) {
            if (s_attempt->th.joinable())
                s_attempt->th.join();
        } else if (s_attempt->th.joinable()) {
            s_attempt->th.detach();
        }
    }
    auto att = std::make_shared<vc_attempt_t>();
    s_attempt = att;
    s_jobs.fetch_add(1);
    try {
        att->th = std::thread([att, body = std::move(body)]() mutable {
            try { body(); } catch (...) { /* no exception may escape a worker */ }
            body = nullptr; /* destroy SDK captures BEFORE advertising completion */
            att->done.store(true, std::memory_order_release);
            s_jobs.fetch_sub(1);
        });
    } catch (...) {
        s_jobs.fetch_sub(1);
        att->done.store(true, std::memory_order_release);
        throw;
    }
    return att;
}

/* Reap the current attempt if it finished (cheap, non-blocking). */
void lk_attempt_reap(void)
{
    if (s_attempt && s_attempt->done.load(std::memory_order_acquire)
        && s_attempt->th.joinable())
        s_attempt->th.join();
}

/* Bounded wait for the CURRENT attempt only.  Returns true when it finished
 * and was joined; false on timeout (the attempt is detached and the caller
 * must not run the SDK dispose under it). */
bool lk_attempt_shutdown_wait(int bound_ms)
{
    if (!s_attempt || !s_attempt->th.joinable())
        return true;
    int waited = 0;
    while (!s_attempt->done.load(std::memory_order_acquire) &&
           waited < bound_ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        waited += 50;
    }
    if (s_attempt->done.load(std::memory_order_acquire)) {
        s_attempt->th.join();
        return true;
    }
    s_attempt->th.detach();
    return false;
}

void lk_park_zombie(std::shared_ptr<livekit::Room> room)
{
    std::lock_guard<std::mutex> lk(s_zombies_mtx);
    s_zombie_rooms.push_back(std::move(room));
}

/* Engine state, console and OpenAL belong to the game thread. SDK callbacks
 * only enqueue owned values; delivery rechecks the generation after dequeue.
 * Separate bounded queues prevent audio traffic starving lifecycle events. */
enum class EventType { Connected, Disconnected, Join, Leave, Speaking, Audio };
struct VoiceEvent {
    uint64_t gen;
    EventType type;
    std::string id, text;
    bool speaking = false;
    std::vector<float> pcm;
};
std::mutex s_events_mutex;
std::deque<VoiceEvent> s_events, s_audio_events;

void lk_event(uint64_t gen, EventType type, const std::string &id,
              const std::string &text = {}, bool speaking = false,
              std::vector<float> pcm = {})
{
    if (!lk_gen_live(gen)) return;
    std::lock_guard<std::mutex> lock(s_events_mutex);
    if (type == EventType::Leave) {
        s_audio_events.erase(std::remove_if(s_audio_events.begin(), s_audio_events.end(),
            [&](const VoiceEvent &e) { return e.gen == gen && e.id == id; }), s_audio_events.end());
    }
    auto &queue = type == EventType::Audio ? s_audio_events : s_events;
    if (queue.size() >= 256) queue.pop_front();
    queue.push_back({gen, type, id, text, speaking, std::move(pcm)});
}

class Q2RoomDelegate : public livekit::RoomDelegate {
public:
    void onParticipantConnected(livekit::Room &room,
                                const livekit::ParticipantConnectedEvent &e) override {
        const uint64_t gen = s_generation.load(std::memory_order_acquire);
        if (&room != s_active_room.load(std::memory_order_acquire)) return;
        if (!e.participant) return;
        lk_event(gen, EventType::Join, e.participant->identity(), e.participant->name());
    }

    void onParticipantDisconnected(livekit::Room &room,
                                   const livekit::ParticipantDisconnectedEvent &e) override {
        const uint64_t gen = s_generation.load(std::memory_order_acquire);
        if (&room != s_active_room.load(std::memory_order_acquire)) return;
        if (!e.participant) return;
        std::string id = e.participant->identity();
        {
            std::lock_guard<std::mutex> lk(s_speakers_mtx);
            s_active_speakers.erase(id);
        }
        lk_event(gen, EventType::Leave, id);
    }

    void onTrackSubscribed(livekit::Room &room,
                           const livekit::TrackSubscribedEvent &e) override {
        const uint64_t gen = s_generation.load(std::memory_order_acquire);
        if (&room != s_active_room.load(std::memory_order_acquire)) return;
        if (!e.participant || !e.track) {
            std::fprintf(stderr, "VC_LK: onTrackSubscribed with null participant/track\n");
            return;
        }
        std::string id = e.participant->identity();
        livekit::TrackKind k = e.track->kind();
        std::fprintf(stderr, "VC_LK: onTrackSubscribed id=%s kind=%d\n",
                     id.c_str(), (int)k);
        if (k != livekit::TrackKind::KIND_AUDIO) return;
        lk_event(gen, EventType::Join, id, e.participant->name());

        auto counter = std::make_shared<int>(0);
        room.setOnAudioFrameCallback(
            id, livekit::TrackSource::SOURCE_MICROPHONE,
            [id, counter, gen](const livekit::AudioFrame &frame) {
                if (!lk_gen_live(gen)) return;   /* stale session's frames */
                if (*counter < 3) {
                    std::fprintf(stderr,
                                 "VC_LK: audio frame #%d from %s: samples=%d rate=%d ch=%d\n",
                                 *counter, id.c_str(),
                                 frame.samples_per_channel(),
                                 frame.sample_rate(),
                                 frame.num_channels());
                    (*counter)++;
                }
                const auto &d = frame.data();
                const auto frames = std::min<std::size_t>(960, d.size());
                std::vector<float> fpcm(frames);
                for (std::size_t i = 0; i < frames; ++i)
                    fpcm[i] = static_cast<float>(d[i]) / 32768.0f;
                lk_event(gen, EventType::Audio, id, {}, false, std::move(fpcm));
            });
        std::fprintf(stderr, "VC_LK: audio callback installed for %s\n", id.c_str());
    }

    void onTrackUnsubscribed(livekit::Room &room,
                             const livekit::TrackUnsubscribedEvent &e) override {
        if (&room != s_active_room.load(std::memory_order_acquire)) return;
        if (!e.participant) return;
        if (!e.track || e.track->kind() != livekit::TrackKind::KIND_AUDIO) return;
        room.clearOnAudioFrameCallback(e.participant->identity(),
                                       livekit::TrackSource::SOURCE_MICROPHONE);
    }

    void onActiveSpeakersChanged(livekit::Room &room,
                                 const livekit::ActiveSpeakersChangedEvent &e) override {
        const uint64_t gen = s_generation.load(std::memory_order_acquire);
        if (&room != s_active_room.load(std::memory_order_acquire)) return;

        std::unordered_set<std::string> new_speakers;
        for (auto *p : e.speakers)
            if (p) new_speakers.insert(p->identity());

        std::lock_guard<std::mutex> lk(s_speakers_mtx);
        for (const auto &id : new_speakers)
            if (s_active_speakers.find(id) == s_active_speakers.end())
                lk_event(gen, EventType::Speaking, id, {}, true);
        for (const auto &id : s_active_speakers)
            if (new_speakers.find(id) == new_speakers.end())
                lk_event(gen, EventType::Speaking, id, {}, false);

        s_active_speakers = std::move(new_speakers);
    }

    void onDisconnected(livekit::Room &room,
                        const livekit::DisconnectedEvent &) override {
        /* Only the ACTIVE room may report a remote disconnect; a room being
         * torn down (active pointer already cleared) or a stale generation
         * must not flip the state machine of its successor. */
        const uint64_t gen = s_generation.load(std::memory_order_acquire);
        if (&room != s_active_room.load(std::memory_order_acquire)) return;
        lk_event(gen, EventType::Disconnected, "remote disconnect");
    }
};

Q2RoomDelegate s_delegate;

} // namespace

extern "C" {

bool vc_lk_init(const vc_lk_callbacks_t *cb)
{
    if (cb) s_cb = *cb;
    livekit::initialize();
    std::fputs("Q2PRO-X Voice: LiveKit adapter initialized (real media).\n", stdout);
    return true;
}

bool vc_lk_connect(const char *relay_url, const char *room_name, const char *token)
{
    if (!relay_url || !room_name || !token) return false;
    vc_lk_disconnect(); /* retire any failed/predecessor room off-thread */
    if (s_jobs.load() >= 8) return false;

    /* New connection attempt = new generation.  Everything captured by the
     * previous attempt's lambdas is fenced out from this moment on. */
    const uint64_t gen = s_generation.fetch_add(1, std::memory_order_acq_rel) + 1;

    try {
    auto room_ptr = std::make_shared<livekit::Room>();
    room_ptr->setDelegate(&s_delegate);
    s_room = room_ptr;
    s_active_room.store(room_ptr.get(), std::memory_order_release);

    auto src = std::make_shared<livekit::AudioSource>(VC_SAMPLE_RATE, VC_CHANNELS, 0);
    s_audio_source = src;

    std::string url(relay_url), rname(room_name), tok(token);

    lk_attempt_spawn([room_ptr, src, url, rname, tok, gen]() {
        livekit::RoomOptions opts;
        opts.auto_subscribe = true;

        bool ok = false;
        try {
            ok = room_ptr->Connect(url, tok, opts);
        } catch (const std::exception &ex) {
            std::fprintf(stderr, "Q2PRO-X Voice: LiveKit Connect threw: %s\n", ex.what());
            ok = false;
        } catch (...) {
            ok = false;
        }

        if (!lk_gen_live(gen)) {
            /* This attempt was superseded or torn down while connecting.
             * Nobody else owns this room: leave it confirmed if it did
             * connect, so no stale identity lingers on the relay. */
            if (ok && !room_ptr->Disconnect(VC_DISCONNECT_ACK_MS))
                lk_park_zombie(room_ptr);
            return;
        }

        if (ok) {
            try {
                auto *lp = room_ptr->localParticipant();
                if (lp) {
                    lp->publishAudioTrack("microphone", src,
                                          livekit::TrackSource::SOURCE_MICROPHONE);
                }
            } catch (const std::exception &ex) {
                std::fprintf(stderr, "Q2PRO-X Voice: publishAudioTrack threw: %s\n", ex.what());
            } catch (...) {
            }
            /* Import the initial participant snapshot BEFORE reporting the
             * room as connected: participants already present (including a
             * previous instance of ourselves) must have C-side entries by
             * the time their first audio frame is deliverable.  Idempotent
             * on the C side by exact identity. */
            try {
                for (const auto &rp : room_ptr->remoteParticipants()) {
                    if (!rp) continue;
                    if (!lk_gen_live(gen)) break;
                    lk_event(gen, EventType::Join, rp->identity(), rp->name());
                }
            } catch (...) {
            }
            lk_event(gen, EventType::Connected, rname);
        } else {
            lk_event(gen, EventType::Disconnected, "connect failed");
        }
    });
    } catch (...) {
        vc_lk_disconnect();
        return false;
    }

    return true;
}

void vc_lk_disconnect(void)
{
    /* Fence FIRST: from here on no callback of the dying session (delegate,
     * audio lambdas, late connect thread) can reach the C layer. */
    s_generation.fetch_add(1, std::memory_order_acq_rel);
    s_active_room.store(nullptr, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(s_speakers_mtx);
        s_active_speakers.clear();
    }
    /* Transfer the room AND source to a worker. Confirmed leave/destructors
     * may wait for the relay/SDK; the game thread must never do that work. */
    auto room = std::move(s_room);
    auto source = std::move(s_audio_source);
    if (room) {
        auto predecessor = s_attempt;
        try {
        lk_attempt_spawn([room, source, predecessor]() {
            /* Never run Disconnect concurrently with Connect/publish. This
             * wait belongs to the retiring worker, never the game thread. */
            while (predecessor && !predecessor->done.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (!room->Disconnect(VC_DISCONNECT_ACK_MS)) {
                std::fprintf(stderr, "Q2PRO-X Voice: confirmed leave timed out; room parked for SDK dispose fallback\n");
                lk_park_zombie(room);
            }
        });
        } catch (...) {
            /* Thread exhaustion must not run SDK destructors on the game
             * thread. Preserve the handles for final SDK disposal. */
            std::lock_guard<std::mutex> lock(s_zombies_mtx);
            s_zombie_rooms.push_back(room);
            s_zombie_sources.push_back(source);
        }
    }
    {
        std::lock_guard<std::mutex> lock(s_events_mutex);
        s_events.clear();
        s_audio_events.clear();
    }

    /* A finished attempt can be reaped here; an in-flight one keeps running
     * fenced (its generation is stale) and completes only its own object. */
    lk_attempt_reap();
}

void vc_lk_frame(void)
{
    std::deque<VoiceEvent> events, audio;
    {
        std::lock_guard<std::mutex> lock(s_events_mutex);
        events.swap(s_events);
        audio.swap(s_audio_events);
    }
    auto deliver = [](const VoiceEvent &e) {
        if (!lk_gen_live(e.gen)) return;
        switch (e.type) {
        case EventType::Connected:
            if (s_cb.on_connected) s_cb.on_connected(e.id.c_str()); break;
        case EventType::Disconnected:
            if (s_cb.on_disconnected) s_cb.on_disconnected(e.id.c_str()); break;
        case EventType::Join:
            if (s_cb.on_participant_join) s_cb.on_participant_join(e.id.c_str(), e.text.c_str()); break;
        case EventType::Leave:
            if (s_cb.on_participant_leave) s_cb.on_participant_leave(e.id.c_str()); break;
        case EventType::Speaking:
            if (s_cb.on_speaking_changed) s_cb.on_speaking_changed(e.id.c_str(), e.speaking); break;
        case EventType::Audio:
            if (s_cb.on_audio_frame) s_cb.on_audio_frame(e.id.c_str(), e.pcm.data(), (int)e.pcm.size()); break;
        }
    };
    for (const auto &e : events) deliver(e);
    for (const auto &e : audio) deliver(e);
    lk_attempt_reap();
}

void vc_lk_publish_audio(const int16_t *pcm, int frames, int sample_rate)
{
    if (!pcm || frames <= 0) return;
    auto src = s_audio_source;
    if (!src) return;

    try {
        std::vector<int16_t> data(pcm, pcm + frames);
        livekit::AudioFrame frame(std::move(data), sample_rate, VC_CHANNELS, frames);
        src->captureFrame(frame, 20);
    } catch (...) {
        /* Drop frame on timeout / error. */
    }
}

/* Runtime proof of the per-attempt ownership, without any network: attempt A
 * completes AFTER attempt B superseded it while B is still blocked; A's
 * completion must not mark B done, and the bounded shutdown wait must time
 * out instead of blocking on B.  Returns true on PASS and appends a short
 * log either way. */
bool vc_lk_lifecycle_selftest(char *log, size_t log_size)
{
    auto put = [&](const char *m) {
        size_t used = std::strlen(log);
        std::snprintf(log + used, log_size > used ? log_size - used : 0,
                      "%s\n", m);
    };
    log[0] = 0;
    bool pass = true;

    std::promise<void> ga, gb;
    auto fa = ga.get_future().share();
    auto fb = gb.get_future().share();

    auto a = lk_attempt_spawn([fa]() { fa.wait(); });
    auto b = lk_attempt_spawn([fb]() { fb.wait(); });   /* supersedes A */
    if (s_attempt != b) { put("FAIL: B is not the current attempt"); pass = false; }

    ga.set_value();                                     /* A finishes late */
    for (int i = 0; i < 100 && !a->done.load(std::memory_order_acquire); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!a->done.load(std::memory_order_acquire)) {
        put("FAIL: A never completed");
        pass = false;
    } else {
        put("ok: A completed after being superseded");
    }
    if (b->done.load(std::memory_order_acquire)) {
        put("FAIL: A's completion marked B as done (shared-flag defect)");
        pass = false;
    } else {
        put("ok: B still owns its incomplete state");
    }

    auto t0 = std::chrono::steady_clock::now();
    bool joined = lk_attempt_shutdown_wait(300);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t0).count();
    if (joined) {
        put("FAIL: shutdown wait joined a still-blocked attempt");
        pass = false;
    } else if (ms < 250 || ms > 2000) {
        put("FAIL: shutdown wait ignored its bound");
        pass = false;
    } else {
        put("ok: shutdown wait timed out on its own bound, no blocking join");
    }

    gb.set_value();                                     /* let B finish */
    for (int i = 0; i < 100 && !b->done.load(std::memory_order_acquire); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    s_attempt.reset();                                  /* clean slate */
    put(pass ? "RESULT: PASS" : "RESULT: FAIL");
    return pass;
}

void vc_lk_set_mic_muted(bool muted)
{
    /* PTT gate in voicechat.c stops publishing when muted;
     * no SDK-level mute needed in Phase 1. */
    (void)muted;
}

static bool skip_exit_handlers;

bool vc_lk_exit_handlers_unsafe(void)
{
    return skip_exit_handlers || s_jobs.load() != 0;
}

void vc_lk_shutdown(void)
{
    vc_lk_disconnect();

    /* Bounded wait for the CURRENT attempt only - a predecessor can never
     * vouch for it (per-attempt completion, Codex B3).  A hung DNS/connect
     * must not hang the exit: after the bound we skip the SDK dispose
     * (process exit tears the transport down, as before the fix). */
    if (!lk_attempt_shutdown_wait(VC_CONNECT_JOIN_MS) || s_jobs.load() != 0) {
        skip_exit_handlers = true;
        std::fprintf(stderr,
                     "Q2PRO-X Voice: connect attempt still busy at exit; "
                     "skipping SDK dispose\n");
        return;
    }
    s_attempt.reset();

    /* Zombie rooms (ack-timeout leaves) intentionally stay alive into this
     * call: livekit::shutdown() runs the synchronous FFI dispose, which
     * closes every still-registered room with ClientInitiated. */
    livekit::shutdown();
    {
        std::lock_guard<std::mutex> lk(s_zombies_mtx);
        s_zombie_rooms.clear();
        s_zombie_sources.clear();
    }
}

} // extern "C"
