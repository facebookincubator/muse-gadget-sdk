/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Push-to-talk voice notes for the GIGA, over the live Link session.
//
// The request/wire format is the SDK's text-reply chat backend for boards
// without PSRAM (esp32/components/muse/muse_chat_link.c, PR539). Reply event
// projection/correlation follows the Linux reader's main-chat shapes, with
// stronger chat/turn fences and fixed memory:
//   press   POST /chat/stream (Daemon service, request body left open),
//           headers x-request-id, x-app-id: hatch-web, Content-Type and
//           Accept: application/json. The body is the voice note JSON of
//           muse_chat_priv.h (MUSE_NOTE_FIELDS: node_id, message "",
//           output_modality "text", device "mcu-wearable", one item
//           {type file, mime_type audio/wav, filename voice_note.wav,
//           data_base64 ...}), streamed while the button is held: a 44-byte
//           WAV header (16 kHz mono PCM16, streaming "unknown" sizes) and the
//           PCM, base64'd in whole 3-byte groups per body chunk.
//   release POST /chat/subscribe with "{}" (NDJSON events, Accept
//           application/x-ndjson), opened before the note's last chunk
//           (its base64 tail + MUSE_HATCH_NOTE_TAIL, ending the body).
//   ack     the note's JSON reply names message_id / reply_to_message_id.
//   reply   subscription events: message.user (the transcript, shown as
//           "heard"), delta.message_start / text_append / message_done and
//           message.assistant tied to the note by reply_to_message_id. The
//           turn ends 3 s after the last reply; 60 s without one fails it.
// Credentials are the session's own (the device's VM binding Link already
// uses); no other route, token or capability is involved, and nothing is
// registered for voice. Audio in is 16 kHz mono signed 16-bit PCM; no codec
// (SBC/ADPCM/Opus) is used on this route. Nothing here logs PCM, transcripts
// or reply text.
//
// Threads: the main thread (UI/capture) calls only the giga_voice_* API at
// the end of this file. Everything else runs on the network worker; the UI
// reads a copied View. Portable C++17 (no Arduino/Mbed): tests/voice runs it.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace giga::voice {

struct WireEvent;
class EventDecoder;

inline constexpr uint32_t kMicRate = 16000;                 // Hz, mono, signed 16-bit
inline constexpr size_t kWavHeader = 44;
inline constexpr size_t kStageBytes = 6144;                 // PCM per body chunk (a multiple of 3)
inline constexpr size_t kChunkBytes = kStageBytes / 3 * 4;  // its base64: 8192
inline constexpr size_t kNoteMaxBytes = kMicRate * 2 * 20;  // 20 s (the SDK's NOTE_MAX_BYTES; Muse stops at 15)
inline constexpr size_t kNoteMinBytes = kMicRate * 2 * 3 / 10;  // under 0.3 s: "DIDN'T CATCH THAT"
// Reserve a complete maximum-length voice note, not just a four-second
// live backlog: temporary upload backpressure must not punch holes in audio.
// 20 s of PCM (640,000 B) plus 1,000 20 ms record headers (8,000 B) fit
// within one fixed power-of-two SDRAM ring. No per-turn allocation.
inline constexpr size_t kRingBytes = 1024u * 1024u;
static_assert((kRingBytes & (kRingBytes - 1)) == 0, "power of two");
static_assert(kNoteMaxBytes + (kNoteMaxBytes / (kMicRate * 2 / 50)) * 8u <= kRingBytes,
              "full 20 s note, including supported capture-block headers");
inline constexpr size_t kMaxPushFrames = 2048;              // per giga_voice_audio() record
inline constexpr size_t kAckMax = 2048;                     // the note's JSON reply (SDK ACK_MAX)
inline constexpr size_t kRowMax = 12288;                    // fixed SDRAM projection-decoder workspace, not a JSON/text limit
inline constexpr size_t kWireRecordMax = 256u * 1024u;       // counted, unbuffered record budget (Linux/PSRAM SDK profile)
inline constexpr size_t kEarlyEvents = 16;                   // compact ordered events held until the note acknowledgement
inline constexpr size_t kEarlyText = 1;                      // metadata prefix only; text lives in unused decoder workspace
inline constexpr size_t kEarlyTextPool = 8192;               // bounded pre-ack text pool, reused inside the 12 KiB workspace
inline constexpr size_t kBoundReplies = 4;
inline constexpr size_t kReplyMax = 2048;                   // the reply kept for the screen
inline constexpr size_t kRowText = kReplyMax;               // a row's text kept: as much as the screen keeps
inline constexpr size_t kHeardMax = 256;
inline constexpr size_t kErrorMax = 72;
inline constexpr uint64_t kOpenRetryMs = 5000;              // a full stream table is waited out this long
inline constexpr uint64_t kReplyTimeoutMs = 60000;          // release -> first reply (SDK REPLY_TIMEOUT_US)
inline constexpr uint64_t kSettleMs = 3000;                 // quiet after a reply ends the turn (SDK SETTLE_US)
inline constexpr uint64_t kTurnCapMs = 180000;              // press -> end, whatever happens (SDK TURN_CAP_US)
inline constexpr uint64_t kHoldMaxMs = 30000;               // a press never released (capture died) ends here
inline constexpr uint64_t kSendStallMs = 15000;             // released, nothing sent/consumed this long: fail
inline constexpr uint64_t kTalkCapMs = kHoldMaxMs + kSendStallMs;  // Talking never lasts longer than this

enum class Phase : uint8_t {
  Idle,      // no turn (or the last one was cleared)
  Talking,   // pressed: the note is streaming up
  Sending,   // released: the note is complete, waiting for Muse's ack
  Waiting,   // acked: waiting for the reply
  Replying,  // reply text arriving
  Done,      // the reply is complete (text stays until the next press/clear)
  Failed,    // error[] says why (SDK wording)
};
const char* PhaseName(Phase p) noexcept;

// What the UI shows. Copied under a lock; strings are NUL-terminated UTF-8,
// cut on character boundaries. Reply Markdown is kept; C0 controls other
// than newline, and DEL, are normalized for the caption view.
struct View {
  uint32_t seq{0};            // changes whenever anything below does
  uint32_t turn{0};           // press number this view belongs to
  Phase phase{Phase::Idle};
  uint32_t talk_ms{0};        // audio sent so far (ms of PCM)
  bool heard_final{false};
  char heard[kHeardMax]{};    // the transcript's tail, once Muse has it
  char reply[kReplyMax]{};    // finished messages, then the one streaming
  bool reply_clipped{false};  // some reply text did not fit (show "... see the Muse app")
  char error[kErrorMax]{};
  // Counters (since boot).
  uint32_t turns{0}, failures{0}, completed{0};
  uint32_t dropped_audio_bytes{0};  // capture refused: backlog full or no turn
};

// ---- Main thread <-> worker ---------------------------------------------------------------

// Single-producer (main) / single-consumer (worker) PCM backlog. Records carry
// the press number they belong to, so audio of a cancelled or replaced press
// is never sent with the next one.
class PcmRing {
 public:
  // `cap`: a power of two below 2^31 (false otherwise: the ring stays off).
  // Cursors are 32-bit and wrap freely; `startCursor` lets tests begin near
  // the wrap.
  bool Init(uint8_t* mem, size_t cap, uint32_t startCursor = 0) noexcept;
  // Main: false (and counted) if it does not fit; frames <= kMaxPushFrames.
  bool Push(uint32_t press, const int16_t* pcm, size_t frames) noexcept;
  // Worker: up to `cap` bytes of `press`'s audio (records of other presses are dropped).
  size_t Pop(uint32_t press, uint8_t* out, size_t cap) noexcept;
  uint32_t dropped_bytes() const noexcept { return dropped_.load(std::memory_order_relaxed); }
  uint32_t capacity() const noexcept { return cap_; }
  uint32_t diagnostic_press() const noexcept { return statsPress_.load(std::memory_order_acquire); }
  uint32_t peak_bytes() const noexcept { return peak_.load(std::memory_order_relaxed); }
  uint32_t accepted_bytes() const noexcept { return accepted_.load(std::memory_order_relaxed); }
  // The press of the newest record refused for lack of room (0: none): that
  // press's note has a gap, whenever the drop happened (also before the
  // worker took the press), so its turn must fail rather than send.
  uint32_t last_drop_press() const noexcept { return dropPress_.load(std::memory_order_acquire); }
  // Committed bytes not yet consumed (diagnostics).
  uint32_t used() const noexcept {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
  }
  // Worker: zeroes and drops every queued record of a press <= `upToPress`
  // (records are in press order; a newer press's records stay). Only bytes
  // the producer has committed are touched.
  void Discard(uint32_t upToPress) noexcept;

 private:
  void Read(uint32_t at, uint8_t* out, size_t n) const noexcept;
  void Write(uint32_t at, const uint8_t* in, size_t n) noexcept;
  void Zero(uint32_t at, size_t n) noexcept;
  uint8_t* mem_{nullptr};
  uint32_t cap_{0}, mask_{0};
  std::atomic<uint32_t> head_{0}, tail_{0};  // byte cursors, mod 2^32 (used = head - tail)
  std::atomic<uint32_t> dropped_{0};
  std::atomic<uint32_t> dropPress_{0};
  std::atomic<uint32_t> statsPress_{0},peak_{0},accepted_{0};
  uint32_t producerPress_{0};               // producer only; metrics reset on a new press
  uint32_t recPress_{0};                    // worker: the record being read
  size_t recLeft_{0};
};

// Press / release from the capture thread, cancel from any thread, read by
// the worker. Presses are numbered; release and cancel name the press they
// end, so a cancel racing a press can never leave a stale "held" state.
struct Controls {
  std::atomic<uint32_t> press{0};    // incremented by each press
  std::atomic<uint32_t> release{0};  // = the press it ends
  std::atomic<uint32_t> cancel{0};   // every press <= this is cancelled
};

// The giga_voice_* calls' state (GigaNetwork.cpp wraps it): press/audio/
// release from one capture thread, Cancel from any thread, Publish from the
// worker. Lock-free; nothing here blocks.
class Front {
 public:
  void Init(PcmRing& ring, Controls& controls) noexcept {
    ring_ = &ring;
    ctl_ = &controls;
    ready_.store(true, std::memory_order_release);
  }
  // Capture thread. False if not ready, or busy (a turn in flight, or a
  // press the worker has not taken yet): nothing changes then.
  bool Press() noexcept;
  bool Audio(const int16_t* pcm, size_t frames) noexcept;
  // Capture thread: Audio() would take this press's PCM now: held (not
  // released or cancelled), and either not yet taken by the worker (pre-roll)
  // or its note still streaming. False once the turn failed, was sent or
  // ended: stop capturing then, without cancelling (the view keeps its error).
  bool AcceptingAudio() const noexcept;
  void Release() noexcept;
  // Any thread.
  void Cancel() noexcept;
  // Worker: after each Client::Step.
  // `allowed`: a turn could start now (session registered, binding current,
  // buffers allocated). Press refuses while it is false, leaving the view.
  // `talking`: the press whose note is streaming (0: none). Audio for a press
  // the worker has taken but no longer streams (failed, cancelled, sent) is
  // refused, so no PCM waits in the backlog after a turn ended.
  void Publish(uint32_t lastPress, bool active, bool allowed, uint32_t talking,
               Phase phase = Phase::Idle) noexcept {
    phase_.store(static_cast<uint8_t>(phase), std::memory_order_release);
    taken_.store(lastPress, std::memory_order_release);
    talking_.store(talking, std::memory_order_release);
    busy_.store(active, std::memory_order_release);
    allowed_.store(allowed, std::memory_order_release);
  }
  // Worker: true once per cancel that found no press to cancel (clear the text).
  bool TakeClear() noexcept { return clear_.exchange(false, std::memory_order_acq_rel); }
  uint32_t dropped_bytes() const noexcept { return dropped_.load(std::memory_order_relaxed); }
  // Any thread: the turn's phase as the worker last published it.
  Phase phase() const noexcept { return static_cast<Phase>(phase_.load(std::memory_order_acquire)); }

 private:
  bool Held() const noexcept;
  PcmRing* ring_{nullptr};
  Controls* ctl_{nullptr};
  std::atomic<bool> ready_{false}, busy_{false}, clear_{false}, allowed_{false};
  std::atomic<uint32_t> taken_{0}, talking_{0}, dropped_{0};
  std::atomic<uint8_t> phase_{0};
  uint32_t press_{0};  // capture thread only
};

// ---- Worker side ----------------------------------------------------------------------------

enum class Io : uint8_t { Ok, Busy, Failed };
struct Header {
  const char* key;
  const char* value;
};

// Requests on the live session (Daemon service). Events come back through
// Client::OnHead/OnBody/OnEnd, from inside the transport's poll; the client
// never calls the transport from those callbacks.
class Transport {
 public:
  virtual ~Transport() = default;
  // `body` (may be empty) goes with the request; `endBody` ends it.
  // `maxBody` bounds the response body (0: unbounded); Busy: retry later
  // (no stream free, or the outbound slot is busy).
  virtual Io Open(const char* verb, const char* path, const Header* headers, size_t count, const uint8_t* body,
                  size_t len, bool endBody, size_t maxBody, uint64_t& id) noexcept = 0;
  virtual Io Send(uint64_t id, const uint8_t* data, size_t len, bool endBody) noexcept = 0;
  virtual void Cancel(uint64_t id) noexcept = 0;
  // A 64-bit random value for x-request-id.
  virtual uint64_t Random() noexcept = 0;
};

// The client's state for diagnostics: numbers and flags only (no stream or
// message ids, no text, no PCM). Worker-owned; copy it under your own lock.
struct Diagnostics {
  uint32_t press{0}, last_press{0};         // the turn's press; the last press taken
  uint32_t release_seen{0}, cancel_seen{0}; // Controls: the press released / cancelled up to
  Phase phase{Phase::Idle};                 // internal phase
  Phase view_phase{Phase::Idle};            // what the view shows (should equal phase)
  bool released{false};                     // the turn has seen its release (or the hold cap)
  bool note_open{false}, sub_open{false};
  bool chunk_pending{false}, chunk_last{false}, final_sent{false};
  bool note_done{false}, note_complete{false}, sub_done{false}, sub_complete{false};
  bool ack_parsed{false};                   // the ack named the note
  int32_t note_http{0}, sub_http{0};
  uint32_t pcm_bytes{0}, stage_len{0}, chunk_len{0}, ack_len{0}, row_len{0}, ring_used{0};
  uint64_t now_ms{0};
  uint64_t turn_age_ms{0}, release_age_ms{0}, end_age_ms{0}, progress_age_ms{0};  // 0: not yet
  uint32_t open_busy{0}, send_busy{0}, sub_busy{0}, sends_ok{0};
  uint32_t rows_parsed{0}, rows_unrelated{0}, final_attempts{0};
  uint32_t wire_record_peak{0}, wire_records_dropped{0}, wire_records_over_limit{0};
  uint32_t rows_other_chat{0}, rows_foreign_parent{0}, rows_unbound{0}, rows_self_parent{0}, other_user_boundaries{0};
  uint32_t early_event_overflows{0}, bound_replies{0};
  bool ack_session_known{false}, scope_session_known{false}, session_from_user{false}, answer_window{false};
  uint32_t ring_capacity{0},ring_peak{0},capture_pcm_bytes{0},accepted_body_bytes{0};
  uint8_t upload_failure{0}; // UploadFailure; survives terminal buffer wipe
  uint64_t upload_stall_ms{0};
};

enum class UploadFailure : uint8_t {None,BacklogFull,SendRejected,NoProgress,TalkCap};
const char* UploadFailureName(UploadFailure code) noexcept;

// Buffers the client needs (fixed; SDRAM on the GIGA): see Client::kMemory.
struct Memory {
  uint8_t* stage;  // kWavHeader + kStageBytes
  char* chunk;     // kChunkBytes + 8
  char* ack;       // kAckMax + 1
  char* row;       // kRowMax
};

class Client {
 public:
  static constexpr size_t kMemory = (kWavHeader + kStageBytes) + (kChunkBytes + 8) + (kAckMax + 1) + kRowMax;

  void Init(Transport& transport, PcmRing& ring, Controls& controls, const Memory& memory) noexcept;

  // One worker step. `owner` is the pairing/VM binding generation (0: not
  // paired); a change ends the turn and clears its text. `ready`: the
  // session is up and registered (requests allowed). `nodeId`: Link's node.
  void Step(uint64_t nowMs, uint32_t owner, bool ready, const char* nodeId) noexcept;

  // Transport events (worker, inside the transport's poll).
  void OnHead(uint64_t id, int status) noexcept;
  void OnBody(uint64_t id, const uint8_t* data, size_t len) noexcept;
  // complete: the response ended normally; otherwise it was reset, timed
  // out, refused as too large, or the session closed.
  void OnEnd(uint64_t id, bool complete, bool tooLarge) noexcept;

  bool Active() const noexcept { return phase_ != Phase::Idle && phase_ != Phase::Done && phase_ != Phase::Failed; }
  // Clears the last turn's text (a cancel with no turn in flight).
  void ClearText() noexcept {
    if (!Active() && (view_.reply[0] || view_.heard[0] || view_.error[0] || phase_ != Phase::Idle)) Clear();
  }
  // The last press number this client has taken (started or refused).
  uint32_t last_press() const noexcept { return lastPress_; }
  // The press whose note is streaming now (0: none).
  uint32_t talking_press() const noexcept { return phase_ == Phase::Talking ? press_ : 0; }
  const View& view() const noexcept { return view_; }
  // Worker: the turn's state as numbers (see Diagnostics).
  Diagnostics diagnostics(uint64_t nowMs) const noexcept;

 private:
  template<size_t TextBytes> struct EventRow {
    char type[16];
    bool ready;
    bool clipped;
    uint64_t seq;
    char event[24];
    char msg[80];
    char reply_to[80];
    char session[80];
    char role[16];
    bool dropped, over_limit;
    uint32_t wire_bytes;
    char text[TextBytes];
  };
  using Row = EventRow<kRowText>;
  using EarlyRow = EventRow<kEarlyText>;
  struct Stream {
    uint64_t id{0};
    int status{0};
    bool done{false}, complete{false}, tooLarge{false};
  };

  void StartTurn(uint64_t now, uint32_t press, uint32_t owner, bool ready, const char* nodeId) noexcept;
  void EndStreams() noexcept;
  void WipeTurnBuffers() noexcept;
  void InitDecoder() noexcept;
  void Fail(const char* why) noexcept;
  void Clear() noexcept;
  void Touch() noexcept { ++view_.seq; }
  bool OpenNote(uint64_t now, const char* nodeId) noexcept;
  bool PumpAudio(uint64_t now, bool released) noexcept;
  bool SendStage(bool last) noexcept;
  void NoteSent(uint64_t now) noexcept;
  bool OpenSubscription() noexcept;
  void OnAck() noexcept;
  void DrainRows(uint64_t now) noexcept;
  void OnRow(Row& r, uint64_t now) noexcept;
  void SubscriptionError(int status) noexcept;
  void RowData(const uint8_t* data, size_t len, bool end) noexcept;
  static void WireEventReady(void* context, const WireEvent& event) noexcept;
  void ReceiveEvent(const WireEvent& event) noexcept;
  void SubscriptionEvent() noexcept;
  bool SameChat(const Row& row) noexcept;
  bool Bound(const char* id) const noexcept;
  bool Bind(const char* id) noexcept;
  bool Related(const Row& r) noexcept;
  void Reject(const char* id) noexcept;
  bool Rejected(const char* id) const noexcept;
  void RefreshReply() noexcept;
  Io OpenWithHeaders(const char* path, bool json, const char* accept, const uint8_t* body, size_t len, bool end,
                     size_t maxBody, uint64_t& id) noexcept;

  Transport* t_{nullptr};
  PcmRing* ring_{nullptr};
  Controls* ctl_{nullptr};
  Memory mem_{};
  EventDecoder* decoder_{nullptr};
  char* earlyText_{nullptr};
  uint16_t earlyOffset_[kEarlyEvents]{},earlySize_[kEarlyEvents]{};
  size_t earlyTextUsed_{0};
  View view_{};
  Phase phase_{Phase::Idle};
  uint32_t press_{0}, lastPress_{0}, lastCancel_{0}, owner_{0}, dropSeen_{0};
  uint64_t tStart_{0}, tEnd_{0}, tReply_{0}, tOpenUntil_{0}, tReleased_{0}, tProgress_{0};
  uint32_t openBusy_{0}, sendBusy_{0}, subBusy_{0}, sendsOk_{0}, rowsParsed_{0}, rowsUnrelated_{0},
      finalAttempts_{0};
  bool released_{false}, ackParsed_{false};
  UploadFailure uploadFailure_{UploadFailure::None};
  uint32_t acceptedBodyBytes_{0};
  uint64_t failedAt_{0};
  uint64_t nowSeen_{0};  // the time of the current Step (for progress stamps)
  bool noteOpen_{false}, subOpen_{false}, finalSent_{false}, chunkPending_{false}, chunkLast_{false};
  size_t chunkLen_{0}, stageLen_{0}, pcmBytes_{0}, ackLen_{0}, rowLen_{0};
  bool ackOverflow_{false}, rowOverflow_{false}, skippedBig_{false}, earlyEvicted_{false};
  bool heard_{false}, replied_{false}, afterNote_{false};
  bool answerWindow_{false}, earlyOverflow_{false}, ackSessionKnown_{false}, sessionFromUser_{false};
  char sessionId_[80]{};
  char bound_[kBoundReplies][80]{};
  unsigned boundCount_{0};
  EarlyRow early_[kEarlyEvents]{};
  unsigned earlyCount_{0};
  uint32_t wireRecordPeak_{0}, wireRecordsDropped_{0}, wireRecordsOverLimit_{0};
  uint32_t rowsOtherChat_{0}, rowsForeignParent_{0}, rowsUnbound_{0}, rowsSelfParent_{0}, otherUserBoundaries_{0};
  uint32_t earlyEventOverflows_{0};
  Stream note_{}, sub_{};
  char noteId_[80]{}, parentId_[80]{};
  char rejected_[8][80]{};
  unsigned rejectedCount_{0};
  bool rejectedOverflow_{false};
  Row row_{}, delta_{}, pending_[kBoundReplies]{};
  unsigned pendingCount_{0};
  uint64_t lastSeq_{0}, lastRowSeq_{0};
  char seen_[kBoundReplies][80]{};
  unsigned seenCount_{0};
  char committed_[kReplyMax]{};  // finished messages
  Row drain_{};                  // DrainRows' working copy
  char nodeId_[72]{};
};

// ---- Pure pieces (tested on their own) --------------------------------------------------------

// The SDK's streaming WAV header (muse_hatch_wav_header): RIFF/data sizes 0xFFFFFFFF.
void WavHeader(uint8_t out[kWavHeader], uint32_t rate) noexcept;
// Standard base64 with padding; returns the length written (4 * ceil(n/3)).
size_t Base64(const uint8_t* in, size_t n, char* out) noexcept;
// The note's JSON head, as muse_note_head(): '{' + node_id field + MUSE_NOTE_FIELDS.
// Returns its length, 0 if `cap` is too small.
size_t NoteHead(char* out, size_t cap, const char* nodeId) noexcept;
// The note's closing text after the last base64 (MUSE_HATCH_NOTE_TAIL).
extern const char kNoteTail[];

}  // namespace giga::voice

// ---- Main-thread API (implemented by GigaNetwork.cpp) ---------------------------------------
// All return immediately; none draws, blocks on the network or allocates.

// Callers: press/audio/release from ONE capture thread (or the main thread),
// cancel from any thread. All are lock-free and never block.
//
// The on-screen hold began (after the capture's own input checks): starts a
// new turn. False, and nothing changes (the last reply stays on screen), if
// the voice runtime is not running, the session is not registered on the
// current binding (offline, connecting, re-binding), or a turn is still busy
// (talking, sending or waiting for its reply; giga_voice_cancel() first to
// abandon it).
bool giga_voice_press();
// Captured audio for the current press: 16 kHz mono signed 16-bit PCM, any
// number of frames (split into records of kMaxPushFrames). Copied; the
// caller keeps its buffer. False (and counted) if no press is held or the
// full-note backlog is full (the turn then fails "CAN'T KEEP UP").
bool giga_voice_audio(const int16_t* pcm, size_t frames);
// Capture thread, every chunk: whether giga_voice_audio() would take PCM
// for the held press. False once that turn failed, was sent or ended (the
// view keeps its error/reply): stop the ADC without cancelling.
bool giga_voice_accepting_audio();
// The hold ended: the note is finished and sent.
void giga_voice_release();
// Abandons the current turn (and clears its text from the view). Safe from
// any thread, concurrently with the capture thread's calls.
void giga_voice_cancel();
// Any thread: the current turn's phase only (lock-free, no copy), e.g. for a
// barge-in check inside drawing code.
giga::voice::Phase giga_voice_phase();
// Copies the current view; returns its seq (copy only when it changed:
// pass the last seq seen as `since`, 0 to always copy).
uint32_t giga_voice_view(giga::voice::View& out, uint32_t since = 0);
