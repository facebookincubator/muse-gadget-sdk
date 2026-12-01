/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "giga_voice_event_decoder.h"

#include <cstring>

namespace giga::voice {
namespace {

enum State : uint8_t { kBeforeRoot, kObjKeyOrEnd, kObjKey, kColon, kValue, kArrValueOrEnd, kAfterValue,
                       kString, kNumber, kLiteral, kTrailer };
enum Sink : uint8_t { kSinkDiscard, kSinkKey, kSinkTmp, kSinkText };
enum Kind : uint8_t { kObj, kArr };
enum Num : uint8_t { kMinus, kZero, kInt, kFracStart, kFrac, kExpStart, kExpSign, kExp };
enum Field : uint8_t { kNone, kType, kEvent, kEventName, kSeq, kMsgId, kId, kReplyTo, kParent, kSession, kRole,
                       kReady, kDisplayText, kContent, kText, kPayload };
enum Scope : uint8_t { kNoScope, kRoot, kPayloadScope };

constexpr size_t kTextCap = sizeof(WireEvent::text) - 1;  // 2047

struct Name {
  const char* key;
  uint8_t field;
};
// Root: no "id" (link_client reads payload.get("id") only).
constexpr Name kRootNames[] = {{"type", kType}, {"event", kEvent}, {"event_name", kEventName}, {"seq", kSeq},
                               {"message_id", kMsgId}, {"reply_to_message_id", kReplyTo},
                               {"parent_message_id", kParent}, {"session_id", kSession}, {"role", kRole},
                               {"display_text_ready", kReady}, {"display_text", kDisplayText},
                               {"content", kContent}, {"text", kText}, {"payload", kPayload}};
constexpr Name kPayloadNames[] = {{"message_id", kMsgId}, {"id", kId}, {"reply_to_message_id", kReplyTo},
                                  {"parent_message_id", kParent}, {"session_id", kSession}, {"role", kRole},
                                  {"display_text_ready", kReady}, {"display_text", kDisplayText},
                                  {"content", kContent}, {"text", kText}};

bool IsWs(uint8_t c) { return c == ' ' || c == '\t' || c == '\r'; }  // '\n' ends the line
bool IsDigit(uint8_t c) { return c >= '0' && c <= '9'; }
bool IsIdField(uint8_t f) { return f == kMsgId || f == kId || f == kReplyTo || f == kParent || f == kSession; }

void CopyName(char* out, size_t cap, const char* in) {
  size_t n = std::strlen(in);
  if (n >= cap) n = cap - 1;
  std::memcpy(out, in, n);
  out[n] = '\0';
}

}  // namespace

void EventDecoder::Reset() noexcept {
  metrics_ = EventDecoderMetrics{};
  ResetLine();
}

void EventDecoder::ResetLine() noexcept {
  ev_ = WireEvent{};  // also wipes the last line's text and ids
  std::memset(key_, 0, sizeof key_);
  std::memset(tmp_, 0, sizeof tmp_);
  std::memset(kinds_, 0, sizeof kinds_);
  lit_ = nullptr;
  seqVal_ = 0;
  lineBytes_ = hex_ = hiSur_ = u8cp_ = u8min_ = seenRoot_ = seenPayload_ = 0;
  textLen_ = 0;
  keyLen_ = tmpLen_ = tmpCap_ = depth_ = esc_ = u8need_ = numState_ = litPos_ = 0;
  state_ = kBeforeRoot;
  sink_ = kSinkDiscard;
  field_ = kNone;
  fieldScope_ = kNoScope;
  msgPrio_ = replyPrio_ = sessionPrio_ = rolePrio_ = readyPrio_ = textPrio_ = eventPrio_ = 0;
  content_ = skip_ = overLimit_ = malformed_ = idBad_ = keyOver_ = tmpOver_ = inKey_ = payloadOpen_ = seqOk_ = false;
}

void EventDecoder::Fail() noexcept {
  malformed_ = true;
  skip_ = true;  // nothing more of this line is read; resync at its newline
}

void EventDecoder::Feed(const uint8_t* data, size_t len, void* ctx, Emit emit, bool end) noexcept {
  for (size_t i = 0; data != nullptr && i < len; ++i) {
    const uint8_t c = data[i];
    ++metrics_.wire_bytes;
    if (c == '\n') {
      EndLine(ctx, emit);
      continue;
    }
    if (lineBytes_ != UINT32_MAX) ++lineBytes_;
    if (!IsWs(c)) content_ = true;
    if (skip_) continue;
    if (lineBytes_ > kLineMax) {
      overLimit_ = true;
      skip_ = true;
      continue;
    }
    Byte(c);
  }
  if (end && (content_ || lineBytes_ != 0)) EndLine(ctx, emit);
}

void EventDecoder::EndLine(void* ctx, Emit emit) noexcept {
  const uint32_t bytes = lineBytes_;
  if (bytes > metrics_.largest_line) metrics_.largest_line = bytes;
  if (!content_) {
    ++metrics_.empty_lines;
    ResetLine();
    return;
  }
  ++metrics_.lines;
  const bool complete = !skip_ && state_ == kTrailer;
  if (!complete && !overLimit_) malformed_ = true;
  if (!complete || idBad_) {
    char name[sizeof ev_.event] = {};
    if (eventPrio_ != 0) CopyName(name, sizeof name, ev_.event);
    ++metrics_.dropped;
    if (overLimit_) ++metrics_.over_limit;
    else if (malformed_) ++metrics_.malformed;
    else ++metrics_.unusable_ids;
    if (bytes >= metrics_.largest_dropped) {
      metrics_.largest_dropped = bytes;
      CopyName(metrics_.largest_dropped_event, sizeof metrics_.largest_dropped_event, name);
    }
    CopyName(metrics_.last_dropped_event, sizeof metrics_.last_dropped_event, name);
    const bool over = overLimit_, bad = malformed_ && !overLimit_;
    ev_ = WireEvent{};
    ev_.wire_bytes = bytes;
    ev_.dropped = true;
    ev_.over_limit = over;
    ev_.malformed = bad;
    ev_.usable_ids = false;
    ev_.ready = false;
  } else {
    ev_.wire_bytes = bytes;
    ++metrics_.events;
    if (ev_.clipped) ++metrics_.clipped;
  }
  if (emit != nullptr) emit(ctx, ev_);
  ResetLine();
}

bool EventDecoder::Push(uint8_t kind) noexcept {
  if (depth_ >= kMaxDepth) {
    Fail();
    return false;
  }
  kinds_[depth_++] = kind;
  return true;
}

void EventDecoder::Pop() noexcept {
  --depth_;
  if (depth_ == 1) payloadOpen_ = false;  // the depth-2 container (the payload, if open) closed
  field_ = kNone;
  state_ = depth_ == 0 ? kTrailer : kAfterValue;
}

void EventDecoder::Byte(uint8_t c) noexcept {
  for (int pass = 0; pass < 2; ++pass) {  // a number's terminator is read twice: once to end it
    switch (state_) {
      case kString:
        StringByte(c);
        return;
      case kNumber:
        if (!NumberByte(c)) return;
        continue;
      case kLiteral:
        LiteralByte(c);
        return;
      default:
        break;
    }
    if (IsWs(c)) return;
    switch (state_) {
      case kBeforeRoot:
        if (c == '{' && Push(kObj)) state_ = kObjKeyOrEnd;
        else Fail();
        return;
      case kObjKeyOrEnd:
        if (c == '"') BeginString(true);
        else if (c == '}') Pop();
        else Fail();
        return;
      case kObjKey:
        if (c == '"') BeginString(true);
        else Fail();
        return;
      case kColon:
        if (c == ':') state_ = kValue;
        else Fail();
        return;
      case kArrValueOrEnd:
        if (c == ']') {
          Pop();
          return;
        }
        field_ = kNone;
        BeginValue(c);
        return;
      case kValue:
        BeginValue(c);
        return;
      case kAfterValue: {
        const uint8_t top = kinds_[depth_ - 1];
        if (c == ',') {
          if (top == kObj) {
            state_ = kObjKey;
          } else {
            state_ = kValue;
            field_ = kNone;
          }
        } else if ((c == '}' && top == kObj) || (c == ']' && top == kArr)) {
          Pop();
        } else {
          Fail();
        }
        return;
      }
      default:  // kTrailer: only whitespace after the object
        Fail();
        return;
    }
  }
}

void EventDecoder::BeginValue(uint8_t c) noexcept {
  if (c == '"') {
    BeginString(false);
    return;
  }
  if (c == '{' || c == '[') {
    if (IsIdField(field_)) idBad_ = true;
    const bool payload = c == '{' && field_ == kPayload && depth_ == 1;
    field_ = kNone;
    if (!Push(c == '{' ? kObj : kArr)) return;
    if (payload) payloadOpen_ = true;
    state_ = c == '{' ? kObjKeyOrEnd : kArrValueOrEnd;
    return;
  }
  if (c == '-' || IsDigit(c)) {
    if (IsIdField(field_)) idBad_ = true;
    numState_ = c == '-' ? kMinus : c == '0' ? kZero : kInt;
    seqOk_ = field_ == kSeq && c != '-';
    seqVal_ = IsDigit(c) ? static_cast<uint64_t>(c - '0') : 0;
    state_ = kNumber;
    return;
  }
  if (c == 't' || c == 'f' || c == 'n') {
    lit_ = c == 't' ? "true" : c == 'f' ? "false" : "null";
    litPos_ = 1;
    state_ = kLiteral;
    return;
  }
  Fail();
}

bool EventDecoder::NumberByte(uint8_t c) noexcept {
  const bool digit = IsDigit(c);
  switch (numState_) {
    case kMinus:
      if (!digit) break;
      numState_ = c == '0' ? kZero : kInt;
      return false;
    case kZero:
    case kInt:
      if (digit) {
        if (numState_ == kZero) break;  // a leading zero
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (seqVal_ > (UINT64_MAX - d) / 10) seqOk_ = false;
        else seqVal_ = seqVal_ * 10 + d;
        return false;
      }
      if (c == '.') {
        numState_ = kFracStart;
        seqOk_ = false;
        return false;
      }
      if (c == 'e' || c == 'E') {
        numState_ = kExpStart;
        seqOk_ = false;
        return false;
      }
      goto done;
    case kFracStart:
      if (!digit) break;
      numState_ = kFrac;
      return false;
    case kFrac:
      if (digit) return false;
      if (c == 'e' || c == 'E') {
        numState_ = kExpStart;
        return false;
      }
      goto done;
    case kExpStart:
      if (c == '+' || c == '-') {
        numState_ = kExpSign;
        return false;
      }
      if (!digit) break;
      numState_ = kExp;
      return false;
    case kExpSign:
      if (!digit) break;
      numState_ = kExp;
      return false;
    default:  // kExp
      if (digit) return false;
      goto done;
  }
  Fail();
  return false;
done:
  if (field_ == kSeq && seqOk_) ev_.seq = seqVal_;
  field_ = kNone;
  state_ = kAfterValue;
  return true;  // read c again, after the number
}

void EventDecoder::LiteralByte(uint8_t c) noexcept {
  if (c != static_cast<uint8_t>(lit_[litPos_])) {
    Fail();
    return;
  }
  if (lit_[++litPos_] != '\0') return;
  if (lit_[0] != 'n') {  // true / false
    if (IsIdField(field_)) idBad_ = true;
    if (field_ == kReady && fieldScope_ > readyPrio_) {
      ev_.ready = lit_[0] == 't';
      readyPrio_ = fieldScope_;
    }
  }
  field_ = kNone;
  state_ = kAfterValue;
}

void EventDecoder::BeginString(bool key) noexcept {
  inKey_ = key;
  esc_ = 0;
  hiSur_ = 0;
  u8need_ = 0;
  state_ = kString;
  if (key) {
    sink_ = kSinkKey;
    keyLen_ = 0;
    keyOver_ = false;
    return;
  }
  sink_ = kSinkDiscard;
  tmpLen_ = 0;
  tmpOver_ = false;
  switch (field_) {
    case kType:
    case kRole:
      sink_ = kSinkTmp;
      tmpCap_ = 15;
      break;
    case kEvent:
    case kEventName:
      sink_ = kSinkTmp;
      tmpCap_ = 23;
      break;
    case kMsgId:
    case kId:
    case kReplyTo:
    case kParent:
    case kSession:
      sink_ = kSinkTmp;
      tmpCap_ = 79;
      break;
    case kDisplayText:
    case kContent:
    case kText: {
      const uint8_t rank = field_ == kDisplayText ? 3 : field_ == kContent ? 2 : 1;
      const uint8_t prio = static_cast<uint8_t>((fieldScope_ == kPayloadScope ? 3 : 0) + rank);
      if (prio > textPrio_) {  // decoded straight into the event: a better text replaces it
        textPrio_ = prio;
        textLen_ = 0;
        ev_.text[0] = '\0';
        ev_.clipped = false;
        sink_ = kSinkText;
      }
      break;
    }
    default:
      break;
  }
}

void EventDecoder::StringByte(uint8_t c) noexcept {
  if (u8need_ != 0) {
    if ((c & 0xC0) != 0x80) {
      Fail();
      return;
    }
    u8cp_ = (u8cp_ << 6) | (c & 0x3Fu);
    if (--u8need_ != 0) return;
    if (u8cp_ < u8min_ || (u8cp_ >= 0xD800 && u8cp_ <= 0xDFFF) || u8cp_ > 0x10FFFF) {
      Fail();  // overlong, a surrogate, or past U+10FFFF
      return;
    }
    PutCode(u8cp_);
    return;
  }
  if (esc_ == 1) {
    uint32_t cp;
    if (hiSur_ != 0 && c != 'u') {
      Fail();
      return;
    }
    switch (c) {
      case '"': cp = '"'; break;
      case '\\': cp = '\\'; break;
      case '/': cp = '/'; break;
      case 'b': cp = 8; break;
      case 'f': cp = 12; break;
      case 'n': cp = 10; break;
      case 'r': cp = 13; break;
      case 't': cp = 9; break;
      case 'u':
        esc_ = 2;
        hex_ = 0;
        return;
      default:
        Fail();
        return;
    }
    esc_ = 0;
    PutCode(cp);
    return;
  }
  if (esc_ >= 2) {
    uint32_t v;
    if (IsDigit(c)) v = static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') v = static_cast<uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') v = static_cast<uint32_t>(c - 'A' + 10);
    else {
      Fail();
      return;
    }
    hex_ = hex_ << 4 | v;
    if (++esc_ < 6) return;
    esc_ = 0;
    uint32_t cp = hex_;
    if (hiSur_ != 0) {
      if (cp < 0xDC00 || cp > 0xDFFF) {
        Fail();  // a high surrogate not followed by a low one
        return;
      }
      cp = 0x10000 + ((hiSur_ - 0xD800) << 10) + (cp - 0xDC00);
      hiSur_ = 0;
    } else if (cp >= 0xD800 && cp <= 0xDBFF) {
      hiSur_ = cp;
      return;
    } else if ((cp >= 0xDC00 && cp <= 0xDFFF) || cp == 0) {
      Fail();  // a lone low surrogate; \u0000 (refused, as the SDK's setup reader)
      return;
    }
    PutCode(cp);
    return;
  }
  if (hiSur_ != 0 && c != '\\') {
    Fail();
    return;
  }
  if (c == '"') {
    EndString();
    return;
  }
  if (c == '\\') {
    esc_ = 1;
    return;
  }
  if (c < 0x20) {
    Fail();  // a raw control character
    return;
  }
  if (c < 0x80) {
    PutCode(c);
    return;
  }
  if (c >= 0xC2 && c <= 0xDF) {
    u8need_ = 1;
    u8cp_ = c & 0x1Fu;
    u8min_ = 0x80;
  } else if (c >= 0xE0 && c <= 0xEF) {
    u8need_ = 2;
    u8cp_ = c & 0x0Fu;
    u8min_ = 0x800;
  } else if (c >= 0xF0 && c <= 0xF4) {
    u8need_ = 3;
    u8cp_ = c & 0x07u;
    u8min_ = 0x10000;
  } else {
    Fail();
  }
}

void EventDecoder::PutCode(uint32_t cp) noexcept {
  char b[4];
  size_t n;
  if (cp < 0x80) {
    b[0] = static_cast<char>(cp);
    n = 1;
  } else if (cp < 0x800) {
    b[0] = static_cast<char>(0xC0 | (cp >> 6));
    b[1] = static_cast<char>(0x80 | (cp & 0x3F));
    n = 2;
  } else if (cp < 0x10000) {
    b[0] = static_cast<char>(0xE0 | (cp >> 12));
    b[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    b[2] = static_cast<char>(0x80 | (cp & 0x3F));
    n = 3;
  } else {
    b[0] = static_cast<char>(0xF0 | (cp >> 18));
    b[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    b[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    b[3] = static_cast<char>(0x80 | (cp & 0x3F));
    n = 4;
  }
  switch (sink_) {
    case kSinkKey:
      if (!keyOver_ && keyLen_ + n < sizeof key_) {
        std::memcpy(key_ + keyLen_, b, n);
        keyLen_ = static_cast<uint8_t>(keyLen_ + n);
      } else {
        keyOver_ = true;  // no recognized key is this long: never a prefix match
      }
      break;
    case kSinkTmp:
      if (!tmpOver_ && tmpLen_ + n <= tmpCap_) {
        std::memcpy(tmp_ + tmpLen_, b, n);
        tmpLen_ = static_cast<uint8_t>(tmpLen_ + n);
      } else {
        tmpOver_ = true;
      }
      break;
    case kSinkText:
      if (!ev_.clipped && textLen_ + n <= kTextCap) {  // whole characters only
        std::memcpy(ev_.text + textLen_, b, n);
        textLen_ = static_cast<uint16_t>(textLen_ + n);
      } else {
        ev_.clipped = true;  // nothing after the first character left out
      }
      break;
    default:
      break;
  }
}

void EventDecoder::Classify() noexcept {
  field_ = kNone;
  fieldScope_ = kNoScope;
  const uint8_t scope = depth_ == 1 ? kRoot : (depth_ == 2 && payloadOpen_) ? kPayloadScope : kNoScope;
  if (scope == kNoScope || keyOver_) return;
  const Name* names = scope == kRoot ? kRootNames : kPayloadNames;
  const size_t count = scope == kRoot ? sizeof kRootNames / sizeof kRootNames[0]
                                      : sizeof kPayloadNames / sizeof kPayloadNames[0];
  for (size_t i = 0; i < count; ++i) {
    if (std::strcmp(key_, names[i].key) != 0) continue;
    uint32_t& seen = scope == kRoot ? seenRoot_ : seenPayload_;
    const uint32_t bit = 1u << names[i].field;
    if (seen & bit) {
      Fail();  // the same key twice: ambiguous, never last-one-wins
      return;
    }
    seen |= bit;
    field_ = names[i].field;
    fieldScope_ = scope;
    return;
  }
}

void EventDecoder::EndString() noexcept {
  if (inKey_) {
    key_[keyLen_] = '\0';
    Classify();
    if (!skip_) state_ = kColon;
    return;
  }
  state_ = kAfterValue;
  tmp_[tmpLen_] = '\0';
  const bool payload = fieldScope_ == kPayloadScope;
  char* out = nullptr;
  size_t cap = 0;
  uint8_t* prio = nullptr;
  uint8_t rank = 0;
  switch (field_) {
    case kType:
      if (!tmpOver_) CopyName(ev_.type, sizeof ev_.type, tmp_);
      break;
    case kEvent:
    case kEventName:
      out = ev_.event, cap = sizeof ev_.event, prio = &eventPrio_, rank = field_ == kEvent ? 2 : 1;
      break;
    case kRole:
      out = ev_.role, cap = sizeof ev_.role, prio = &rolePrio_, rank = payload ? 2 : 1;
      break;
    case kMsgId:
    case kId:
      out = ev_.msg, cap = sizeof ev_.msg, prio = &msgPrio_;
      rank = field_ == kId ? 1 : payload ? 3 : 2;
      break;
    case kReplyTo:
    case kParent:
      out = ev_.reply_to, cap = sizeof ev_.reply_to, prio = &replyPrio_;
      rank = static_cast<uint8_t>((payload ? 2 : 0) + (field_ == kReplyTo ? 2 : 1));
      break;
    case kSession:
      out = ev_.session, cap = sizeof ev_.session, prio = &sessionPrio_, rank = payload ? 2 : 1;
      break;
    default:
      if (sink_ == kSinkText) ev_.text[textLen_] = '\0';
      break;
  }
  if (out != nullptr) {
    if (tmpOver_) {
      if (IsIdField(field_)) idBad_ = true;  // an id too long to compare: fail closed
    } else if (tmpLen_ != 0 && rank > *prio) {  // "" is absent (`or` in the reference)
      CopyName(out, cap, tmp_);
      *prio = rank;
    }
  }
  std::memset(tmp_, 0, sizeof tmp_);
  field_ = kNone;
}

}  // namespace giga::voice
