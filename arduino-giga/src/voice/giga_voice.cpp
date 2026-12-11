/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Push-to-talk voice notes over the live Link session: see giga_voice.h for
// the contract (esp32/components/muse/muse_chat_link.c, PR539).
#include "giga_voice.h"
#include "giga_voice_event_decoder.h"
#include <new>

#include <cstdio>
#include <cstring>

namespace giga::voice {

const char kNoteTail[] = "\"}]}";  // MUSE_HATCH_NOTE_TAIL

namespace {

// MUSE_NOTE_FIELDS (muse_chat_priv.h), byte for byte; tests/voice compares it.
constexpr char kNoteFields[] =
    "\"message\":\"\",\"output_modality\":\"text\",\"device\":\"mcu-wearable\","
    "\"items\":[{\"type\":\"file\","
    "\"mime_type\":\"audio/wav\",\"filename\":\"voice_note.wav\",\"data_base64\":\"";
constexpr size_t kNodeMax = 64;  // MUSE_CHAT_NODE_MAX

void PutLe(uint8_t* p, uint32_t v, int n) {
  for (int i = 0; i < n; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

void Copy(char* out, size_t cap, const char* in) {
  if (cap == 0) return;
  size_t n = in ? std::strlen(in) : 0;
  if (n >= cap) {
    n = cap - 1;
    while (n && (static_cast<unsigned char>(in[n]) & 0xC0) == 0x80) --n;
  }
  if (n) std::memcpy(out, in, n);
  out[n] = '\0';
}

// Appends whole UTF-8 characters; true if all of `text` fit.
bool Append(char* out, size_t cap, const char* text) {
  size_t used = std::strlen(out), n = std::strlen(text);
  bool all = true;
  if (n >= cap - used) {
    all = false;
    n = cap - used - 1;
    while (n && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) --n;
  }
  std::memcpy(out + used, text, n);
  out[used + n] = '\0';
  return all;
}

// The last `cap - 1` bytes of `src`, starting on a character boundary.
void Tail(char* out, size_t cap, const char* src) {
  size_t len = std::strlen(src);
  const char* p = src;
  if (len >= cap) {
    p = src + len - (cap - 1);
    while ((static_cast<unsigned char>(*p) & 0xC0) == 0x80) ++p;
  }
  while (*p == ' ' || *p == '\n') ++p;
  Copy(out, cap, p);
}

// ---- Subscription rows, read in place (muse_chat_link.c) ----

struct Scan {
  const char *p, *end;
};

void SkipWs(Scan* s) {
  while (s->p < s->end && (*s->p == ' ' || *s->p == '\n' || *s->p == '\r' || *s->p == '\t')) ++s->p;
}

bool Expect(Scan* s, char c) {
  SkipWs(s);
  if (s->p < s->end && *s->p == c) {
    ++s->p;
    return true;
  }
  return false;
}

int Hex4(const char* p) {
  int v = 0;
  for (int i = 0; i < 4; ++i) {
    char c = p[i];
    if(!((c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F')))return -1;
    v = v << 4 | (c >= '0' && c <= '9'   ? c - '0'
                  : c >= 'a' && c <= 'f' ? c - 'a' + 10
                  : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                         : 0);
  }
  return v;
}

// Reads the string at s->p into out (may be null), cut to fit on a character
// boundary; `*cut` (if given) is set when it was cut.
bool ReadString(Scan* s, char* out, size_t cap, bool* cut = nullptr) {
  if (s->p >= s->end || *s->p != '"') return false;
  size_t n = 0;
  bool clipped = false;
  for (++s->p; s->p < s->end && *s->p != '"'; ++s->p) {
    char buf[4];
    if(static_cast<unsigned char>(*s->p)<32)return false;
    size_t len = 1;
    buf[0] = *s->p;
    if (*s->p == '\\' && ++s->p < s->end) {
      switch (*s->p) {
        case 'n': buf[0] = '\n'; break;
        case 't': case 'r': case 'b': case 'f': buf[0] = ' '; break;
        case 'u': {
          if (s->end - s->p < 5) return false;
          int decoded=Hex4(s->p+1);if(decoded<0)return false;
          uint32_t c = static_cast<uint32_t>(decoded);
          s->p += 4;
          if (c >= 0xD800 && c < 0xDC00) {
            if (s->end - s->p < 7 || s->p[1] != '\\' || s->p[2] != 'u') return false;
            int decodedLow=Hex4(s->p+3);if(decodedLow<0)return false;
            uint32_t low = static_cast<uint32_t>(decodedLow);
            if (low < 0xDC00 || low > 0xDFFF) return false;
            c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
            s->p += 6;
          } else if (c >= 0xDC00 && c <= 0xDFFF) {
            return false;
          }
          if(c==0)return false;
          if (c < 0x80) {
            buf[0] = static_cast<char>(c);
          } else if (c < 0x800) {
            buf[0] = static_cast<char>(0xC0 | c >> 6);
            buf[1] = static_cast<char>(0x80 | (c & 63));
            len = 2;
          } else if (c < 0x10000) {
            buf[0] = static_cast<char>(0xE0 | c >> 12);
            buf[1] = static_cast<char>(0x80 | (c >> 6 & 63));
            buf[2] = static_cast<char>(0x80 | (c & 63));
            len = 3;
          } else {
            buf[0] = static_cast<char>(0xF0 | c >> 18);
            buf[1] = static_cast<char>(0x80 | (c >> 12 & 63));
            buf[2] = static_cast<char>(0x80 | (c >> 6 & 63));
            buf[3] = static_cast<char>(0x80 | (c & 63));
            len = 4;
          }
          break;
        }
        case '"': case '\\': case '/': buf[0]=*s->p;break;
        default: return false;
      }
    }
    if (out && !clipped && n + len < cap) {
      std::memcpy(out + n, buf, len);
      n += len;
    } else if (out) {
      clipped = true;
    }
  }
  if (out && cap) {
    if (clipped && n) {
      size_t start = n - 1;
      while (start && (static_cast<unsigned char>(out[start]) & 0xC0) == 0x80) --start;
      unsigned char lead = static_cast<unsigned char>(out[start]);
      size_t need = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
      if (n - start < need) n = start;
    }
    out[n] = '\0';
    if (clipped && cut) *cut = true;
  }
  if (s->p >= s->end) return false;
  ++s->p;
  return true;
}

// Steps over one value: a string, number, literal, or a whole object or array.
bool SkipValue(Scan* s) {
  int depth = 0;
  SkipWs(s);
  while (s->p < s->end) {
    char c = *s->p;
    if (c == '"') {
      if (!ReadString(s, nullptr, 0)) return false;
    } else if (c == '{' || c == '[') {
      ++depth;
      ++s->p;
    } else if (c == '}' || c == ']') {
      if (!depth) return true;
      --depth;
      ++s->p;
    } else if (c == ',' && !depth) {
      return true;
    } else {
      ++s->p;
    }
    if (!depth && (c == '"' || c == '}' || c == ']')) return true;
  }
  return false;
}

bool ReadField(Scan* s, char* out, size_t cap, bool* cut = nullptr) {
  SkipWs(s);
  return s->p < s->end && *s->p == '"' ? ReadString(s, out, cap, cut) : SkipValue(s);
}

}  // namespace

// ---- Pure pieces ----------------------------------------------------------------------------

const char* PhaseName(Phase p) noexcept {
  switch (p) {
    case Phase::Idle: return "idle";
    case Phase::Talking: return "talking";
    case Phase::Sending: return "sending";
    case Phase::Waiting: return "waiting";
    case Phase::Replying: return "replying";
    case Phase::Done: return "done";
    case Phase::Failed: return "failed";
  }
  return "?";
}

const char* UploadFailureName(UploadFailure code) noexcept {
  switch(code) {
    case UploadFailure::None:return "none";
    case UploadFailure::BacklogFull:return "backlog_full";
    case UploadFailure::SendRejected:return "send_rejected";
    case UploadFailure::NoProgress:return "no_progress";
    case UploadFailure::TalkCap:return "talk_cap";
  }
  return "unknown";
}

void WavHeader(uint8_t h[kWavHeader], uint32_t rate) noexcept {
  std::memcpy(h, "RIFF", 4);
  PutLe(h + 4, UINT32_MAX, 4);
  std::memcpy(h + 8, "WAVEfmt ", 8);
  PutLe(h + 16, 16, 4);
  PutLe(h + 20, 1, 2);  // PCM
  PutLe(h + 22, 1, 2);  // mono
  PutLe(h + 24, rate, 4);
  PutLe(h + 28, rate * 2, 4);
  PutLe(h + 32, 2, 2);
  PutLe(h + 34, 16, 2);
  std::memcpy(h + 36, "data", 4);
  PutLe(h + 40, UINT32_MAX, 4);
}

size_t Base64(const uint8_t* in, size_t n, char* out) noexcept {
  static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  char* o = out;
  size_t i = 0;
  for (; i + 2 < n; i += 3) {
    uint32_t v = static_cast<uint32_t>(in[i]) << 16 | static_cast<uint32_t>(in[i + 1]) << 8 | in[i + 2];
    *o++ = A[v >> 18];
    *o++ = A[v >> 12 & 63];
    *o++ = A[v >> 6 & 63];
    *o++ = A[v & 63];
  }
  if (i < n) {
    uint32_t v = static_cast<uint32_t>(in[i]) << 16 | (i + 1 < n ? static_cast<uint32_t>(in[i + 1]) << 8 : 0u);
    *o++ = A[v >> 18];
    *o++ = A[v >> 12 & 63];
    *o++ = i + 1 < n ? A[v >> 6 & 63] : '=';
    *o++ = '=';
  }
  return static_cast<size_t>(o - out);
}

size_t NoteHead(char* out, size_t cap, const char* node) noexcept {
  static const char head[] = "\"node_id\":\"";
  const size_t need = 1 + (sizeof head - 1) + kNodeMax + 2 + (sizeof kNoteFields - 1) + 1;
  if (out == nullptr || cap < need) return 0;
  size_t o = 0;
  out[o++] = '{';
  std::memcpy(out + o, head, sizeof head - 1);
  o += sizeof head - 1;
  size_t k = 0;
  for (const char* c = node ? node : ""; *c && k < kNodeMax; ++c) {
    char ch = *c;
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' ||
        ch == '_' || ch == '.' || ch == ':') {
      out[o++] = ch;
      ++k;
    }
  }
  out[o++] = '"';
  out[o++] = ',';
  std::memcpy(out + o, kNoteFields, sizeof kNoteFields);
  return o + sizeof kNoteFields - 1;
}

// ---- PcmRing ----------------------------------------------------------------------------------

bool PcmRing::Init(uint8_t* mem, size_t cap, uint32_t startCursor) noexcept {
  mem_ = nullptr;
  cap_ = mask_ = 0;
  recLeft_ = 0;
  producerPress_=0;statsPress_=0;peak_=0;accepted_=0;dropped_=0;dropPress_=0;
  if (mem == nullptr || cap < 64 || cap >= (1u << 31) || (cap & (cap - 1)) != 0) return false;
  mem_ = mem;
  std::memset(mem_,0,cap); // initialization precedes both threads; no old SDRAM audio survives
  cap_ = static_cast<uint32_t>(cap);
  mask_ = cap_ - 1;
  head_.store(startCursor, std::memory_order_relaxed);
  tail_.store(startCursor, std::memory_order_release);
  return true;
}

void PcmRing::Write(uint32_t at, const uint8_t* in, size_t n) noexcept {
  const uint32_t o = at & mask_;
  const size_t first = cap_ - o < n ? cap_ - o : n;
  std::memcpy(mem_ + o, in, first);
  if (n > first) std::memcpy(mem_, in + first, n - first);
}

void PcmRing::Read(uint32_t at, uint8_t* out, size_t n) const noexcept {
  const uint32_t o = at & mask_;
  const size_t first = cap_ - o < n ? cap_ - o : n;
  std::memcpy(out, mem_ + o, first);
  if (n > first) std::memcpy(out + first, mem_, n - first);
}

bool PcmRing::Push(uint32_t press, const int16_t* pcm, size_t frames) noexcept {
  const size_t bytes = frames * 2;
  if (mem_ == nullptr || pcm == nullptr || frames == 0 || frames > kMaxPushFrames) {
    if (frames) dropped_.fetch_add(static_cast<uint32_t>(bytes), std::memory_order_relaxed);
    return false;
  }
  if(press!=producerPress_) {
    producerPress_=press;peak_=0;accepted_=0;
    statsPress_.store(press,std::memory_order_release);
  }
  const uint32_t head = head_.load(std::memory_order_relaxed);
  const uint32_t tail = tail_.load(std::memory_order_acquire);
  const uint32_t used = head - tail;  // mod 2^32
  if (8u + bytes > cap_ - used) {
    dropped_.fetch_add(static_cast<uint32_t>(bytes), std::memory_order_relaxed);
    dropPress_.store(press, std::memory_order_release);
    return false;
  }
  uint8_t hdr[8];
  PutLe(hdr, press, 4);
  PutLe(hdr + 4, static_cast<uint32_t>(bytes), 4);
  Write(head, hdr, 8);
  Write(head + 8u, reinterpret_cast<const uint8_t*>(pcm), bytes);
  const uint32_t nextUsed=used+8u+static_cast<uint32_t>(bytes);
  if(nextUsed>peak_.load(std::memory_order_relaxed))peak_.store(nextUsed,std::memory_order_relaxed);
  accepted_.fetch_add(static_cast<uint32_t>(bytes),std::memory_order_relaxed);
  head_.store(head + 8u + static_cast<uint32_t>(bytes), std::memory_order_release);
  return true;
}

void PcmRing::Zero(uint32_t at, size_t n) noexcept {
  while (n) {
    const uint32_t o = at & mask_;
    const size_t k = cap_ - o < n ? cap_ - o : n;
    std::memset(mem_ + o, 0, k);
    at += static_cast<uint32_t>(k);
    n -= k;
  }
}

// Bytes are zeroed as they are consumed (before the tail moves past them):
// the backlog never keeps PCM that was already read or dropped.
size_t PcmRing::Pop(uint32_t press, uint8_t* out, size_t cap) noexcept {
  if (mem_ == nullptr) return 0;
  size_t got = 0;
  uint32_t tail = tail_.load(std::memory_order_relaxed);
  while (got < cap) {
    const uint32_t head = head_.load(std::memory_order_acquire);
    if (recLeft_ == 0) {
      if (head - tail < 8u) break;
      uint8_t hdr[8];
      Read(tail, hdr, 8);
      Zero(tail, 8);
      tail += 8u;
      recPress_ = static_cast<uint32_t>(hdr[0]) | static_cast<uint32_t>(hdr[1]) << 8 |
                  static_cast<uint32_t>(hdr[2]) << 16 | static_cast<uint32_t>(hdr[3]) << 24;
      recLeft_ = static_cast<size_t>(hdr[4]) | static_cast<size_t>(hdr[5]) << 8 | static_cast<size_t>(hdr[6]) << 16 |
                 static_cast<size_t>(hdr[7]) << 24;
    }
    if (recPress_ != press) {  // another press's audio: never sent with this one
      Zero(tail, recLeft_);
      tail += static_cast<uint32_t>(recLeft_);
      recLeft_ = 0;
      continue;
    }
    const size_t n = recLeft_ < cap - got ? recLeft_ : cap - got;
    Read(tail, out + got, n);
    Zero(tail, n);
    tail += static_cast<uint32_t>(n);
    recLeft_ -= n;
    got += n;
  }
  tail_.store(tail, std::memory_order_release);
  return got;
}

void PcmRing::Discard(uint32_t upToPress) noexcept {
  if (mem_ == nullptr) return;
  uint32_t tail = tail_.load(std::memory_order_relaxed);
  const uint32_t head = head_.load(std::memory_order_acquire);  // committed bytes only
  for (;;) {
    if (recLeft_ == 0) {
      if (head - tail < 8u) break;
      uint8_t hdr[8];
      Read(tail, hdr, 8);
      const uint32_t press = static_cast<uint32_t>(hdr[0]) | static_cast<uint32_t>(hdr[1]) << 8 |
                             static_cast<uint32_t>(hdr[2]) << 16 | static_cast<uint32_t>(hdr[3]) << 24;
      if (press > upToPress) break;  // a newer press's audio: kept
      recPress_ = press;
      recLeft_ = static_cast<size_t>(hdr[4]) | static_cast<size_t>(hdr[5]) << 8 | static_cast<size_t>(hdr[6]) << 16 |
                 static_cast<size_t>(hdr[7]) << 24;
      Zero(tail, 8);
      tail += 8u;
    } else if (recPress_ > upToPress) {
      break;
    }
    Zero(tail, recLeft_);
    tail += static_cast<uint32_t>(recLeft_);
    recLeft_ = 0;
  }
  tail_.store(tail, std::memory_order_release);  // published only after the bytes are zero
}

// ---- Front ------------------------------------------------------------------------------------

bool Front::Held() const noexcept {
  return press_ != 0 && ctl_->release.load(std::memory_order_acquire) != press_ &&
         ctl_->cancel.load(std::memory_order_acquire) < press_;
}

bool Front::Press() noexcept {
  if (!ready_.load(std::memory_order_acquire) || !allowed_.load(std::memory_order_acquire)) return false;
  const uint32_t pressed = ctl_->press.load(std::memory_order_acquire);
  if (busy_.load(std::memory_order_acquire) || taken_.load(std::memory_order_acquire) != pressed) return false;
  press_ = ctl_->press.fetch_add(1, std::memory_order_acq_rel) + 1;
  return true;
}

bool Front::AcceptingAudio() const noexcept {
  // Before the worker takes the press, audio waits (pre-roll); once taken,
  // only while its note streams.
  if (!ready_.load(std::memory_order_acquire) || !Held()) return false;
  return taken_.load(std::memory_order_acquire) != press_ || talking_.load(std::memory_order_acquire) == press_;
}

bool Front::Audio(const int16_t* pcm, size_t frames) noexcept {
  if (!AcceptingAudio()) {
    dropped_.fetch_add(static_cast<uint32_t>(frames * 2), std::memory_order_relaxed);
    return false;
  }
  bool ok = true;
  while (frames && ok) {
    const size_t n = frames < kMaxPushFrames ? frames : kMaxPushFrames;
    ok = ring_->Push(press_, pcm, n);  // a full backlog fails the turn (CAN'T KEEP UP), never a gap
    pcm += n;
    frames -= n;
  }
  return ok;
}

void Front::Release() noexcept {
  if (ready_.load(std::memory_order_acquire) && Held()) ctl_->release.store(press_, std::memory_order_release);
}

void Front::Cancel() noexcept {
  if (!ready_.load(std::memory_order_acquire)) return;
  // Every press made so far is cancelled (raised monotonically: a press
  // racing this load is newer and unaffected).
  const uint32_t upTo = ctl_->press.load(std::memory_order_acquire);
  uint32_t cur = ctl_->cancel.load(std::memory_order_acquire);
  while (cur < upTo && !ctl_->cancel.compare_exchange_weak(cur, upTo, std::memory_order_acq_rel)) {
  }
  if (cur >= upTo) clear_.store(true, std::memory_order_release);
}

// ---- Client -----------------------------------------------------------------------------------

void Client::Init(Transport& transport, PcmRing& ring, Controls& controls, const Memory& memory) noexcept {
  t_ = &transport;
  ring_ = &ring;
  ctl_ = &controls;
  mem_ = memory;
  InitDecoder();
  lastPress_ = ctl_->press.load(std::memory_order_acquire);
  lastCancel_ = ctl_->cancel.load(std::memory_order_acquire);
  dropSeen_ = ring_->dropped_bytes();
}

void Client::InitDecoder() noexcept {
  static_assert(sizeof(EventDecoder)+alignof(EventDecoder)-1+kEarlyTextPool<=kRowMax,"projection and pre-ACK text workspace budget");
  static_assert(EventDecoder::kLineMax==kWireRecordMax,"wire-record limit");
  if(!mem_.row)return;
  std::memset(mem_.row,0,kRowMax);
  uintptr_t p=reinterpret_cast<uintptr_t>(mem_.row);
  p=(p+alignof(EventDecoder)-1)&~static_cast<uintptr_t>(alignof(EventDecoder)-1);
  decoder_=new(reinterpret_cast<void*>(p)) EventDecoder();
  earlyText_=reinterpret_cast<char*>(p+sizeof(EventDecoder));earlyTextUsed_=0;
}

Io Client::OpenWithHeaders(const char* path, bool json, const char* accept, const uint8_t* body, size_t len,
                           bool end, size_t maxBody, uint64_t& id) noexcept {
  char reqId[40];
  const uint64_t r = t_->Random();
  std::snprintf(reqId, sizeof reqId, "muse-%08lx-%08lx", static_cast<unsigned long>(r >> 32 & 0xffffffffu),
                static_cast<unsigned long>(r & 0xffffffffu));
  Header h[4];
  size_t n = 0;
  h[n++] = {"x-request-id", reqId};
  h[n++] = {"x-app-id", "hatch-web"};
  if (json) h[n++] = {"Content-Type", "application/json"};
  h[n++] = {"Accept", accept};
  return t_->Open("POST", path, h, n, body, len, end, maxBody, id);
}

// Nothing of a turn's audio or text stays in the turn buffers once it ends.
void Client::WipeTurnBuffers() noexcept {
  std::memset(mem_.stage, 0, kWavHeader + kStageBytes);
  std::memset(mem_.chunk, 0, kChunkBytes + 8);
  std::memset(mem_.ack, 0, kAckMax + 1);
  if(decoder_)decoder_->~EventDecoder();
  decoder_=nullptr;earlyText_=nullptr;earlyTextUsed_=0;
  std::memset(mem_.row,0,kRowMax);
  std::memset(earlyOffset_,0,sizeof(earlyOffset_));std::memset(earlySize_,0,sizeof(earlySize_));
  std::memset(early_,0,sizeof(early_));
  std::memset(&row_, 0, sizeof row_);
  std::memset(&drain_, 0, sizeof drain_);
  std::memset(pending_, 0, sizeof pending_);
  stageLen_ = chunkLen_ = 0;
}

void Client::EndStreams() noexcept {
  if (note_.id && !note_.done) t_->Cancel(note_.id);
  if (sub_.id && !sub_.done) t_->Cancel(sub_.id);
  note_ = Stream{};
  sub_ = Stream{};
  noteOpen_ = subOpen_ = finalSent_ = chunkPending_ = chunkLast_ = false;
  ackLen_ = rowLen_ = 0;
  ackOverflow_ = rowOverflow_ = skippedBig_ = earlyEvicted_ = false;
  pendingCount_ = earlyCount_ = 0;
  answerWindow_=false;boundCount_=0;
  std::memset(sessionId_,0,sizeof(sessionId_));std::memset(bound_,0,sizeof(bound_));
  lastSeq_ = lastRowSeq_ = 0;
  noteId_[0] = parentId_[0] = '\0';
  rejectedCount_ = 0;
  rejectedOverflow_ = false;
  std::memset(&delta_, 0, sizeof delta_);
  if (mem_.stage != nullptr) WipeTurnBuffers();
  // The ended turn's queued audio (and any older) is zeroed, never sent.
  if (ring_ != nullptr && press_) ring_->Discard(press_);
}

void Client::Fail(const char* why) noexcept {
  failedAt_=nowSeen_;
  EndStreams();
  phase_ = Phase::Failed;
  view_.phase = phase_;
  Copy(view_.error, sizeof view_.error, why);
  ++view_.failures;
  Touch();
}

void Client::Clear() noexcept {
  EndStreams();
  phase_ = Phase::Idle;
  view_.phase = phase_;
  view_.talk_ms = 0;
  std::memset(view_.heard, 0, sizeof view_.heard);  // whole strings, not just the first byte
  std::memset(view_.reply, 0, sizeof view_.reply);
  std::memset(view_.error, 0, sizeof view_.error);
  std::memset(committed_, 0, sizeof committed_);
  std::memset(seen_, 0, sizeof seen_);
  std::memset(noteId_, 0, sizeof noteId_);
  std::memset(parentId_, 0, sizeof parentId_);
  view_.heard_final = view_.reply_clipped = false;
  Touch();
}

void Client::StartTurn(uint64_t now, uint32_t press, uint32_t owner, bool ready, const char* nodeId) noexcept {
  if (owner == 0 || !ready) {
    // Refused before anything changes: the last turn's text stays (the
    // press raced the session going down; Front normally refuses first).
    view_.turn = press;
    phase_ = Phase::Failed;
    view_.phase = phase_;
    Copy(view_.error, sizeof view_.error, owner == 0 ? "MUSE NOT SET UP" : "CAN'T REACH MUSE");
    ++view_.failures;
    Touch();
    return;
  }
  Clear();
  InitDecoder();
  press_ = press;
  owner_ = owner;
  tStart_ = tProgress_ = now;
  tEnd_ = tReply_ = tReleased_ = 0;
  released_ = ackParsed_ = false;
  uploadFailure_=UploadFailure::None;acceptedBodyBytes_=0;failedAt_=0;
  openBusy_ = sendBusy_ = subBusy_ = sendsOk_ = rowsParsed_ = rowsUnrelated_ = finalAttempts_ = 0;
  wireRecordPeak_=wireRecordsDropped_=wireRecordsOverLimit_=0;
  rowsOtherChat_=rowsForeignParent_=rowsUnbound_=rowsSelfParent_=otherUserBoundaries_=earlyEventOverflows_=0;
  earlyOverflow_=ackSessionKnown_=sessionFromUser_=false;
  stageLen_ = pcmBytes_ = chunkLen_ = 0;
  heard_ = replied_ = afterNote_ = false;
  seenCount_ = 0;
  view_.turn = press;
  ++view_.turns;
  dropSeen_ = ring_->dropped_bytes();
  Copy(nodeId_, sizeof nodeId_, nodeId);
  phase_ = Phase::Talking;
  view_.phase = phase_;
  Touch();
  if (ring_->last_drop_press() == press) {  // a gap before the worker even took the press
    view_.dropped_audio_bytes = ring_->dropped_bytes();
    uploadFailure_=UploadFailure::BacklogFull;
    Fail("CAN'T KEEP UP");
    return;
  }
  tOpenUntil_ = now + kOpenRetryMs;
  (void)OpenNote(now, nodeId_);
}

bool Client::OpenNote(uint64_t now, const char* nodeId) noexcept {
  char head[1 + 11 + 64 + 2 + sizeof kNoteFields + 1];
  const size_t len = NoteHead(head, sizeof head, nodeId);
  uint64_t id = 0;
  const Io io = len ? OpenWithHeaders("/chat/stream", true, "application/json",
                                      reinterpret_cast<const uint8_t*>(head), len, false, kAckMax, id)
                    : Io::Failed;
  if (io == Io::Busy) ++openBusy_;
  if (io == Io::Busy && now < tOpenUntil_) return false;
  if (io != Io::Ok) {
    Fail("CAN'T REACH MUSE");
    return false;
  }
  note_ = Stream{};
  note_.id = id;
  noteOpen_ = true;
  tProgress_ = now;
  WavHeader(mem_.stage, kMicRate);
  stageLen_ = kWavHeader;
  return true;
}

bool Client::SendStage(bool last) noexcept {
  if (finalSent_) return true;  // the note's body is already ended: never a second EOF
  if (last) ++finalAttempts_;
  if (!chunkPending_) {
    size_t n = Base64(mem_.stage, stageLen_, mem_.chunk);
    if (last) {
      std::memcpy(mem_.chunk + n, kNoteTail, sizeof kNoteTail - 1);
      n += sizeof kNoteTail - 1;
    }
    chunkLen_ = n;
    chunkLast_ = last;
    stageLen_ = 0;
  }
  const Io io = t_->Send(note_.id, reinterpret_cast<const uint8_t*>(mem_.chunk), chunkLen_, chunkLast_);
  if (io == Io::Busy) {
    chunkPending_ = true;
    ++sendBusy_;
    return true;
  }
  chunkPending_ = false;
  if (io != Io::Ok) {
    uploadFailure_=UploadFailure::SendRejected;
    Fail("CAN'T KEEP UP");
    return false;
  }
  acceptedBodyBytes_+=static_cast<uint32_t>(chunkLen_);
  ++sendsOk_;
  tProgress_ = nowSeen_;
  if (chunkLast_) finalSent_ = true;
  return true;
}

bool Client::OpenSubscription() noexcept {
  static const uint8_t kEmpty[] = {'{', '}'};
  uint64_t id = 0;
  const Io io = OpenWithHeaders("/chat/subscribe", true, "application/x-ndjson", kEmpty, 2, true, 0, id);
  if (io == Io::Busy) {
    ++subBusy_;
    return false;
  }
  if (io != Io::Ok) {
    Fail("CAN'T SUBSCRIBE TO MUSE");
    return false;
  }
  sub_ = Stream{};
  sub_.id = id;
  subOpen_ = true;
  return true;
}

// Moves audio into the note; on release (or the 20 s cap) finishes it.
void Client::NoteSent(uint64_t now) noexcept {
  ring_->Discard(press_);  // audio past the 20 s cap: never sent, not kept
  std::memset(mem_.stage, 0, kWavHeader + kStageBytes);
  std::memset(mem_.chunk, 0, kChunkBytes + 8);
  tEnd_ = now;
  phase_ = Phase::Sending;
  view_.phase = phase_;
  Touch();
}

bool Client::PumpAudio(uint64_t now, bool released) noexcept {
  if (finalSent_) {  // the EOF went out: the turn is Sending, whatever else
    NoteSent(now);
    return true;
  }
  if (chunkPending_ && chunkLast_) {  // the last chunk waits for the outbound slot
    if (!SendStage(true)) return false;
    if (!chunkPending_) NoteSent(now);
    return true;
  }
  if (!noteOpen_) {
    if (!OpenNote(now, nodeId_)) return phase_ == Phase::Talking;
  }
  if (note_.done) {  // the server ended the note early
    Fail(note_.complete && note_.status == 200 ? "MUSE DIDN'T TAKE IT"
         : note_.status > 0                    ? "MUSE DIDN'T TAKE IT"
                                               : "LOST CONNECTION TO MUSE");
    return false;
  }
  if (chunkPending_ && !chunkLast_) {
    if (!SendStage(false)) return false;
    if (chunkPending_) return true;
  }
  bool capped = pcmBytes_ >= kNoteMaxBytes;
  bool drained = false;
  while (!chunkPending_ && !capped) {
    size_t room = kStageBytes - stageLen_;
    const size_t left = kNoteMaxBytes - pcmBytes_;
    if (room > left) room = left;
    room &= ~static_cast<size_t>(1);
    const size_t got = room ? ring_->Pop(press_, mem_.stage + stageLen_, room) : 0;
    if (got) tProgress_ = now;
    stageLen_ += got;
    pcmBytes_ += got;
    capped = pcmBytes_ >= kNoteMaxBytes;
    if (stageLen_ == kStageBytes) {
      if (!SendStage(false)) return false;
      continue;
    }
    if (got < room || !room) {
      drained = got < room;
      break;
    }
  }
  const uint32_t ms = static_cast<uint32_t>(pcmBytes_ / (kMicRate * 2 / 1000));
  if (ms != view_.talk_ms) {
    view_.talk_ms = ms;
    Touch();
  }
  if (!(released && drained) && !capped) return true;
  if (chunkPending_) return true;
  // The note is complete.
  if (pcmBytes_ < kNoteMinBytes) {
    Fail("DIDN'T CATCH THAT");  // resets the half-sent request
    return false;
  }
  if (!subOpen_) {
    if (!tEnd_) {
      tOpenUntil_ = now + kOpenRetryMs;
      tEnd_ = now;
    }
    if (!OpenSubscription()) {
      if (phase_ == Phase::Talking && now >= tOpenUntil_) Fail("CAN'T SUBSCRIBE TO MUSE");
      return phase_ == Phase::Talking;
    }
  }
  if (!SendStage(true)) return false;
  if (!chunkPending_) NoteSent(now);
  return true;
}

void Client::OnAck() noexcept {
  if (note_.status != 200 || ackOverflow_ || !note_.complete) {
    Fail(note_.tooLarge || ackOverflow_ ? "MUSE ACK DATA LIMIT: SEE APP"
         : note_.status <= 0 ? "LOST CONNECTION TO MUSE" : "MUSE DIDN'T TAKE IT");
    return;
  }
  char id[80]{}, parent[80]{}, session[80]{}, rid[80]{}, rparent[80]{}, rsession[80]{};
  bool haveResult=false;unsigned rootSeen=0,resultSeen=0;
  auto identity=[](Scan* scan,char* out,size_t cap)->bool {
    bool cut=false;
    if(!ReadField(scan,out,cap,&cut) || cut)return false;
    for(const char* p=out;*p;++p)if(static_cast<unsigned char>(*p)<32 || *p==127)return false;
    return true;
  };
  auto member=[&](Scan* scan,const char* key,char* message,char* reply,char* chat,unsigned& seen)->bool {
    unsigned bit=!std::strcmp(key,"message_id")?1u:!std::strcmp(key,"reply_to_message_id")?2u:
                 !std::strcmp(key,"session_id")?4u:0u;
    if(!bit)return SkipValue(scan);
    if(seen&bit)return false;
    seen|=bit;
    return identity(scan,bit==1?message:bit==2?reply:chat,80);
  };
  Scan scan{mem_.ack,mem_.ack+ackLen_};bool ok=Expect(&scan,'{');
  if(ok && !Expect(&scan,'}')) {
    do {
      char key[24];bool cut=false;SkipWs(&scan);
      if(!ReadString(&scan,key,sizeof(key),&cut) || cut || !Expect(&scan,':')) {ok=false;break;}
      SkipWs(&scan);
      if(!std::strcmp(key,"result") && scan.p<scan.end && *scan.p=='{') {
        if(haveResult) {ok=false;break;}
        haveResult=true;++scan.p;
        if(!Expect(&scan,'}')) {
          do {
            char nested[24];bool keyCut=false;SkipWs(&scan);
            if(!ReadString(&scan,nested,sizeof(nested),&keyCut) || keyCut || !Expect(&scan,':')) {ok=false;break;}
            SkipWs(&scan);ok=member(&scan,nested,rid,rparent,rsession,resultSeen);
          } while(ok && Expect(&scan,','));
          ok=ok && Expect(&scan,'}');
        }
      } else ok=member(&scan,key,id,parent,session,rootSeen);
    } while(ok && Expect(&scan,','));
    ok=ok && Expect(&scan,'}');
  }
  SkipWs(&scan);ok=ok && scan.p==scan.end;
  const char* useId=haveResult?rid:id;
  const char* useParent=haveResult?rparent:parent;
  const char* useSession=haveResult?rsession:session;
  if(!ok || !useId[0]) {Fail("MUSE DIDN'T TAKE IT");return;}
  Copy(noteId_,sizeof(noteId_),useId);Copy(parentId_,sizeof(parentId_),useParent);
  Copy(sessionId_,sizeof(sessionId_),useSession);ackSessionKnown_=sessionId_[0]!=0;ackParsed_=true;
  phase_=Phase::Waiting;view_.phase=phase_;Touch();
  // Replay projected events in wire order only once the request identities
  // are known. Losing a boundary before the ACK must never admit an app turn.
  if(earlyOverflow_) {Fail("MUSE REPLY BUFFER LIMIT - TRY AGAIN");return;}
  static_assert(offsetof(Row,text)==offsetof(EarlyRow,text),"event prefix layout");
  unsigned count=earlyCount_;earlyCount_=0;
  for(unsigned i=0;i<count;++i) {
    std::memset(&row_,0,sizeof(row_));
    std::memcpy(&row_,&early_[i],offsetof(Row,text));Copy(row_.text,sizeof(row_.text),earlyText_+earlyOffset_[i]);
    SubscriptionEvent();
  }
  std::memset(early_,0,sizeof(early_));
  std::memset(earlyText_,0,kEarlyTextPool);earlyTextUsed_=0;
  std::memset(earlyOffset_,0,sizeof(earlyOffset_));std::memset(earlySize_,0,sizeof(earlySize_));
}

bool Client::Rejected(const char* id) const noexcept {
  for (unsigned i = 0; i < rejectedCount_; ++i) {
    if (!std::strcmp(rejected_[i], id)) return true;
  }
  return false;
}

void Client::Reject(const char* id) noexcept {
  if (!id[0] || Rejected(id)) return;
  const size_t len = std::strlen(id);
  if (rejectedCount_ == 8 || len >= sizeof rejected_[0]) {
    rejectedOverflow_ = true;
    return;
  }
  std::memcpy(rejected_[rejectedCount_++], id, len + 1);
}

bool Client::SameChat(const Row& r) noexcept {
  if(sessionId_[0] && r.session[0] && std::strcmp(sessionId_,r.session)) {
    ++rowsOtherChat_;return false;
  }
  return true;
}
bool Client::Bound(const char* id) const noexcept {
  if(!id || !id[0])return false;
  for(unsigned i=0;i<boundCount_;++i)if(!std::strcmp(id,bound_[i]))return true;
  return false;
}
bool Client::Bind(const char* id) noexcept {
  if(Bound(id))return true;
  if(!id || !id[0] || boundCount_>=kBoundReplies)return false;
  Copy(bound_[boundCount_++],sizeof(bound_[0]),id);return true;
}
bool Client::Related(const Row& r) noexcept {
  if(!noteId_[0] || !r.msg[0])return false;
  const bool own=!std::strcmp(r.msg,noteId_) || (parentId_[0] && !std::strcmp(r.msg,parentId_));
  if(!std::strcmp(r.event,"message.user"))return own && (!r.role[0] || !std::strcmp(r.role,"user"));
  if(Rejected(r.msg))return false;
  const bool self=r.reply_to[0] && !std::strcmp(r.reply_to,r.msg);
  const bool explicitOwn=r.reply_to[0] && (!std::strcmp(r.reply_to,noteId_) ||
      (parentId_[0] && !std::strcmp(r.reply_to,parentId_)) || Bound(r.reply_to));
  if(self)++rowsSelfParent_;
  if(r.reply_to[0] && !self && !explicitOwn) {
    ++rowsForeignParent_;Reject(r.msg);return false;
  }
  if(explicitOwn) {
    // A unique acknowledged request id binds the chat when an older ACK
    // omitted session_id. Never learn a chat from an unrelated delta.
    if(!sessionId_[0] && r.session[0])Copy(sessionId_,sizeof(sessionId_),r.session);
    return Bind(r.msg);
  }
  if(Bound(r.msg))return true;
  // Live deltas name no request, or name their own reply as parent. Admit a
  // new reply only in the acknowledged note's answer window, with a positive
  // chat match. Missing metadata is never permission to show another turn.
  if(answerWindow_ && sessionId_[0] && r.session[0] && !std::strcmp(sessionId_,r.session) &&
      !rejectedOverflow_)return Bind(r.msg);
  ++rowsUnbound_;return false;
}

void Client::WireEventReady(void* context,const WireEvent& event) noexcept {
  static_cast<Client*>(context)->ReceiveEvent(event);
}
void Client::ReceiveEvent(const WireEvent& event) noexcept {
  if(!Active())return;
  if(event.wire_bytes>wireRecordPeak_)wireRecordPeak_=event.wire_bytes;
  std::memset(&row_,0,sizeof(row_));
  Copy(row_.type,sizeof(row_.type),event.type);Copy(row_.event,sizeof(row_.event),event.event);
  Copy(row_.msg,sizeof(row_.msg),event.msg);Copy(row_.reply_to,sizeof(row_.reply_to),event.reply_to);
  Copy(row_.session,sizeof(row_.session),event.session);Copy(row_.role,sizeof(row_.role),event.role);
  Copy(row_.text,sizeof(row_.text),event.text);
  // The projected caption text is not a terminal/control stream. Keep
  // UTF-8/Markdown and newlines; normalize other C0 controls and DEL.
  for(char* p=row_.text;*p;++p) {
    unsigned char c=static_cast<unsigned char>(*p);
    if((c<32 && c!='\n') || c==127)*p=' ';
  }
  row_.seq=event.seq;row_.ready=event.ready;row_.clipped=event.clipped;
  row_.dropped=event.dropped || !event.usable_ids;row_.over_limit=event.over_limit;row_.wire_bytes=event.wire_bytes;
  if(row_.dropped) {
    ++wireRecordsDropped_;if(row_.over_limit)++wireRecordsOverLimit_;
  }
  if(!row_.dropped && std::strcmp(row_.type,"event"))return;
  if(!ackParsed_) {
    size_t bytes=std::strlen(row_.text)+1;
    if(earlyCount_>=kEarlyEvents || bytes>kEarlyTextPool-earlyTextUsed_) {earlyOverflow_=true;++earlyEventOverflows_;return;}
    EarlyRow& held=early_[earlyCount_];std::memset(&held,0,sizeof(held));
    static_assert(offsetof(Row,text)==offsetof(EarlyRow,text),"event prefix layout");
    std::memcpy(&held,&row_,offsetof(Row,text));
    earlyOffset_[earlyCount_]=static_cast<uint16_t>(earlyTextUsed_);earlySize_[earlyCount_]=static_cast<uint16_t>(bytes);
    std::memcpy(earlyText_+earlyTextUsed_,row_.text,bytes);earlyTextUsed_+=bytes;++earlyCount_;
    return;
  }
  SubscriptionEvent();
}

// subscription_event(): deltas gathered per message, finals queued (two newest).
void Client::SubscriptionEvent() noexcept {
  if(row_.dropped) {
    answerWindow_=afterNote_=false;return;
  }
  // A different chat must neither advance this chat's sequence nor open or
  // close its answer window. Message rows use a lane separate from deltas.
  if(!SameChat(row_)) {++rowsUnrelated_;return;}
  const bool append=!std::strcmp(row_.event,"delta.text_append");
  const bool start=!std::strcmp(row_.event,"delta.message_start");
  const bool done=!std::strcmp(row_.event,"delta.message_done");
  const bool full=!std::strcmp(row_.event,"message.assistant");
  const bool user=!std::strcmp(row_.event,"message.user");
  if((!append && !start && !done && !full && !user) || !row_.msg[0])return;
  uint64_t& last=(user || full)?lastRowSeq_:lastSeq_;
  if(row_.seq && row_.seq<=last)return;
  if(row_.seq)last=row_.seq;
  ++rowsParsed_;
  if(user) {
    const bool own=Related(row_);
    answerWindow_=afterNote_=own;
    if(!own) {++otherUserBoundaries_;++rowsUnrelated_;return;}
    if(!sessionId_[0] && row_.session[0]) {
      Copy(sessionId_,sizeof(sessionId_),row_.session);sessionFromUser_=true;
    }
  } else if(!Related(row_)) {++rowsUnrelated_;return;}
  if(!user) {
    // This is an internal causal binding verified above, not an invented
    // wire parent. Keep the rendering path's existing request-id fence.
    Copy(row_.reply_to,sizeof(row_.reply_to),noteId_);
  }
  if(start || append) {
    if(std::strcmp(delta_.msg,row_.msg)) {std::memset(&delta_,0,sizeof(delta_));Copy(delta_.msg,sizeof(delta_.msg),row_.msg);}
    Copy(delta_.reply_to,sizeof(delta_.reply_to),noteId_);
    if(append && (!Append(delta_.text,sizeof(delta_.text),row_.text) || row_.clipped))delta_.clipped=true;
    return;
  }
  if(!done && !row_.ready)return;
  if(!std::strcmp(row_.msg,delta_.msg) && !row_.text[0]) {
    Copy(row_.text,sizeof(row_.text),delta_.text);row_.clipped=delta_.clipped;
  }
  if(!row_.text[0])return;
  if(!user)Copy(row_.event,sizeof(row_.event),"message.assistant");
  row_.ready=true;
  for(unsigned i=0;i<pendingCount_;++i) {
    if(!std::strcmp(pending_[i].msg,row_.msg)) {pending_[i]=row_;return;}
  }
  if(pendingCount_==kBoundReplies) {
    for(unsigned i=1;i<pendingCount_;++i)pending_[i-1]=pending_[i];
    --pendingCount_;
  }
  pending_[pendingCount_++]=row_;
}

// row_data(): complete lines parsed where they lie; a split line gathered in
// mem_.row; an oversized line skipped through its newline.
void Client::RowData(const uint8_t* data,size_t len,bool end) noexcept {
  if(decoder_)decoder_->Feed(data,len,this,&Client::WireEventReady,end);
}

void Client::OnHead(uint64_t id, int status) noexcept {
  if (id == 0) return;
  if (id == note_.id) note_.status = status;
  else if (id == sub_.id) sub_.status = status;
}

void Client::OnBody(uint64_t id, const uint8_t* data, size_t len) noexcept {
  if (id == 0 || len == 0) return;
  if (id == note_.id) {
    if (ackLen_ + len > kAckMax) {
      ackOverflow_ = true;
    } else {
      std::memcpy(mem_.ack + ackLen_, data, len);
      ackLen_ += len;
      mem_.ack[ackLen_] = '\0';
    }
  } else if (id == sub_.id && sub_.status == 200) {
    RowData(data, len, false);
  }
}

void Client::OnEnd(uint64_t id, bool complete, bool tooLarge) noexcept {
  if (id == 0) return;
  Stream* s = id == note_.id ? &note_ : id == sub_.id ? &sub_ : nullptr;
  if (s == nullptr || s->done) return;
  s->done = true;
  s->complete = complete;
  s->tooLarge = tooLarge;
  if (s == &sub_ && sub_.status == 200) RowData(nullptr, 0, complete);
}

void Client::SubscriptionError(int status) noexcept {
  if (status == 403) Fail("MUSE REPLY ACCESS DENIED (403)");
  else if (status == 401) Fail("MUSE REPLY AUTH REQUIRED (401)");
  else if (sub_.tooLarge) Fail("REPLY TOO LONG: SEE MUSE APP");
  else if (status <= 0 || status == 200) Fail("LOST CONNECTION TO MUSE");
  else {
    char why[kErrorMax];
    std::snprintf(why, sizeof why, "MUSE REPLY ERROR (HTTP %d)", status);
    Fail(why);
  }
}

// on_row(): the transcript from the note's own user row; replies tied to the note.
void Client::OnRow(Row& r, uint64_t now) noexcept {
  if (!std::strcmp(r.event, "message.user")) {
    afterNote_ = !std::strcmp(r.msg, noteId_) || (parentId_[0] && !std::strcmp(r.msg, parentId_));
    if (afterNote_) {
      // "<transcript>\n[file:audio/wav ...]", or "[Voice note]" before transcription.
      char* att = std::strstr(r.text, "\n[file:");
      if (att) *att = '\0';
      if (r.text[0] && std::strcmp(r.text, "[Voice note]") && !heard_) {
        Tail(view_.heard, sizeof view_.heard, r.text);
        view_.heard_final = true;
        heard_ = true;
        Touch();
      }
    }
    return;
  }
  // Only a reply that names this note (directly or via its parent) is shown.
  if (std::strcmp(r.event, "message.assistant") || !r.reply_to[0] ||
      (std::strcmp(r.reply_to, noteId_) && (!parentId_[0] || std::strcmp(r.reply_to, parentId_)))) {
    return;
  }
  if (!r.ready) return;
  for (unsigned i = 0; i < seenCount_; ++i) {
    if (!std::strcmp(r.msg, seen_[i])) return;
  }
  if (!r.text[0]) return;
  if (seenCount_ == kBoundReplies) {
    for(unsigned i=1;i<seenCount_;++i)std::memcpy(seen_[i-1],seen_[i],sizeof(seen_[0]));
    --seenCount_;
  }
  Copy(seen_[seenCount_++], sizeof seen_[0], r.msg);
  bool fit = true;
  if (committed_[0]) fit = Append(committed_, sizeof committed_, " ");
  fit = Append(committed_, sizeof committed_, r.text) && fit;
  if (!fit || r.clipped) view_.reply_clipped = true;
  replied_ = true;
  tReply_ = now;
}

// The reply on screen: finished messages, then the one streaming (only when
// its reply_to names this note).
void Client::RefreshReply() noexcept {
  char next[kReplyMax];
  Copy(next, sizeof next, committed_);
  bool streaming = false;
  if (delta_.msg[0] && delta_.text[0] && noteId_[0] &&
      (!std::strcmp(delta_.reply_to, noteId_) || (parentId_[0] && !std::strcmp(delta_.reply_to, parentId_)))) {
    bool seen = false;
    for (unsigned i = 0; i < seenCount_; ++i) seen |= !std::strcmp(seen_[i], delta_.msg);
    if (!seen) {
      streaming = true;
      if (next[0]) (void)Append(next, sizeof next, " ");
      if (!Append(next, sizeof next, delta_.text) || delta_.clipped) view_.reply_clipped = true;
    }
  }
  if (std::strcmp(next, view_.reply)) {
    Copy(view_.reply, sizeof view_.reply, next);
    Touch();
  }
  if ((replied_ || streaming) && phase_ == Phase::Waiting) {
    phase_ = Phase::Replying;
    view_.phase = phase_;
    Touch();
  }
}

void Client::DrainRows(uint64_t now) noexcept {
  while (pendingCount_) {
    drain_ = pending_[0];  // a member (SDRAM on the GIGA), not the worker's stack
    if (--pendingCount_)for(unsigned i=0;i<pendingCount_;++i)pending_[i]=pending_[i+1];
    OnRow(drain_, now);
  }
}

void Client::Step(uint64_t now, uint32_t owner, bool ready, const char* nodeId) noexcept {
  if (t_ == nullptr) return;
  nowSeen_ = now;
  // The binding changed (unpaired, re-paired, another owner): nothing of this
  // turn survives, its text included.
  if (owner != owner_ && (phase_ != Phase::Idle || view_.heard[0] || view_.reply[0])) {
    Clear();
  }
  owner_ = owner;
  const uint32_t cancel = ctl_->cancel.load(std::memory_order_acquire);
  if (cancel != lastCancel_) {
    lastCancel_ = cancel;
    // Cancels the turn of any press up to `cancel` (and its text); a newer
    // press than the cancel names is not touched.
    if (press_ <= cancel && (phase_ != Phase::Idle || view_.reply[0] || view_.heard[0] || view_.error[0])) Clear();
  }
  const uint32_t press = ctl_->press.load(std::memory_order_acquire);
  if (press != lastPress_) {
    lastPress_ = press;
    if (press > cancel) StartTurn(now, press, owner, ready, nodeId);
  }
  // Audio the capture pushed for an ended press (in the instant before the
  // worker published that it ended) is zeroed and dropped here.
  // That includes a press taken but never started (cancelled or refused
  // before pickup): everything up to the last press taken. A newer press
  // the worker has not taken yet keeps its pre-roll.
  if (phase_ != Phase::Talking && lastPress_) ring_->Discard(lastPress_);
  if (phase_ == Phase::Talking) {
    if (!released_ && (ctl_->release.load(std::memory_order_acquire) == press_ || now - tStart_ >= kHoldMaxMs)) {
      released_ = true;  // latched: a release is never lost or undone
      tReleased_ = now;
    }
    if (ring_->last_drop_press() == press_) {  // this press's audio has a gap: never sent
      dropSeen_ = ring_->dropped_bytes();
      view_.dropped_audio_bytes = dropSeen_;
      uploadFailure_=UploadFailure::BacklogFull;
      Fail("CAN'T KEEP UP");
      return;
    }
    // Deadlines that hold whatever the session does: after the release,
    // nothing sent or consumed for kSendStallMs; Talking past kTalkCapMs.
    const uint64_t lastMove = tProgress_ > tReleased_ ? tProgress_ : tReleased_;
    if ((released_ && now - lastMove >= kSendStallMs) || now - tStart_ >= kTalkCapMs) {
      uploadFailure_=now-tStart_>=kTalkCapMs?UploadFailure::TalkCap:UploadFailure::NoProgress;
      Fail("CAN'T KEEP UP");
      return;
    }
    if (!PumpAudio(now, released_)) return;
  }
  if (phase_ == Phase::Sending || phase_ == Phase::Waiting || phase_ == Phase::Replying) {
    if (phase_ == Phase::Sending && note_.done) {
      OnAck();
      if (phase_ == Phase::Failed) return;
    }
    if (sub_.status < 0 || sub_.status >= 400 || (sub_.done && sub_.status != 200 && sub_.status != 0)) {
      SubscriptionError(sub_.status);
      return;
    }
    if (phase_ != Phase::Sending) {
      DrainRows(now);
      RefreshReply();
      if (sub_.done && !replied_) {
        SubscriptionError(sub_.status);
        return;
      }
    } else if (sub_.done && sub_.status != 200) {
      SubscriptionError(sub_.status);
      return;
    }
    if (replied_) {
      if (now - tReply_ > kSettleMs || now - tStart_ > kTurnCapMs) {
        EndStreams();
        phase_ = Phase::Done;
        view_.phase = phase_;
        ++view_.completed;
        Touch();
      }
    } else if (now - tEnd_ > kReplyTimeoutMs || now - tStart_ > kTurnCapMs) {
      Fail(earlyEvicted_ ? "REPLY BUFFER LIMIT - TRY AGAIN" : "NO MATCHING REPLY FROM MUSE");
    }
  }
}

Diagnostics Client::diagnostics(uint64_t now) const noexcept {
  Diagnostics d;
  auto age = [now](uint64_t t) -> uint64_t { return t && now >= t ? now - t : 0; };
  d.press = press_;
  d.last_press = lastPress_;
  if (ctl_ != nullptr) {
    d.release_seen = ctl_->release.load(std::memory_order_acquire);
    d.cancel_seen = ctl_->cancel.load(std::memory_order_acquire);
  }
  d.phase = phase_;
  d.view_phase = view_.phase;
  d.released = released_;
  d.note_open = noteOpen_;
  d.sub_open = subOpen_;
  d.chunk_pending = chunkPending_;
  d.chunk_last = chunkLast_;
  d.final_sent = finalSent_;
  d.note_done = note_.done;
  d.note_complete = note_.complete;
  d.sub_done = sub_.done;
  d.sub_complete = sub_.complete;
  d.ack_parsed = ackParsed_;
  d.note_http = note_.status;
  d.sub_http = sub_.status;
  d.pcm_bytes = static_cast<uint32_t>(pcmBytes_);
  d.stage_len = static_cast<uint32_t>(stageLen_);
  d.chunk_len = static_cast<uint32_t>(chunkLen_);
  d.ack_len = static_cast<uint32_t>(ackLen_);
  d.row_len = static_cast<uint32_t>(rowLen_);
  d.ring_used = ring_ != nullptr ? ring_->used() : 0;
  d.ring_capacity=ring_!=nullptr?ring_->capacity():0;
  if(ring_ && ring_->diagnostic_press()==press_) {
    d.ring_peak=ring_->peak_bytes();d.capture_pcm_bytes=ring_->accepted_bytes();
    if(ring_->diagnostic_press()!=press_)d.ring_peak=d.capture_pcm_bytes=0;
  }
  d.accepted_body_bytes=acceptedBodyBytes_;
  d.upload_failure=static_cast<uint8_t>(uploadFailure_);
  uint64_t at=failedAt_ && phase_==Phase::Failed?failedAt_:now;
  bool waitingUpload=phase_==Phase::Talking || (phase_==Phase::Failed && uploadFailure_!=UploadFailure::None);
  d.upload_stall_ms=waitingUpload && tProgress_ && at>=tProgress_?at-tProgress_:0;
  d.now_ms = now;
  d.turn_age_ms = phase_ == Phase::Idle ? 0 : age(tStart_);
  d.release_age_ms = age(tReleased_);
  d.end_age_ms = age(tEnd_);
  d.progress_age_ms = age(tProgress_);
  d.open_busy = openBusy_;
  d.send_busy = sendBusy_;
  d.sub_busy = subBusy_;
  d.sends_ok = sendsOk_;
  d.rows_parsed = rowsParsed_;
  d.rows_unrelated = rowsUnrelated_;
  d.final_attempts = finalAttempts_;
  d.wire_record_peak=wireRecordPeak_;d.wire_records_dropped=wireRecordsDropped_;d.wire_records_over_limit=wireRecordsOverLimit_;
  d.rows_other_chat=rowsOtherChat_;d.rows_foreign_parent=rowsForeignParent_;d.rows_unbound=rowsUnbound_;
  d.rows_self_parent=rowsSelfParent_;d.other_user_boundaries=otherUserBoundaries_;
  d.early_event_overflows=earlyEventOverflows_;d.bound_replies=boundCount_;
  d.ack_session_known=ackSessionKnown_;d.scope_session_known=sessionId_[0]!=0 || ackSessionKnown_ || sessionFromUser_;
  d.session_from_user=sessionFromUser_;d.answer_window=answerWindow_;
  return d;
}

}  // namespace giga::voice
