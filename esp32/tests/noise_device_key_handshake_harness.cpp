/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Runs the firmware's device-key handshake (components/noise_device_key_auth with
// the noise_core, the attestation verifier and the PSA backend) against
// tests/vectors/device_handshake_transcript_v1.json and an in-test Noise XX
// responder, through both a message-level fake and the WebSocket framing code
// extracted from main/noise_control.cpp.

#include <sys/types.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/DeviceAuthInitiator.h>
#include <xplat/noise/core/InitiatorHandshake.h>
#include <xplat/noise/core/PrivateAuth.h>
#include <xplat/noise/core/PsaCryptoBackend.h>

#include "esp_log.h"
#include "noise_device_key_attestation.h"
#include "noise_device_key_auth.h"
#include "noise_device_key_handshake.h"
#include "noise_device_key_time.h"

#include "device_handshake_vectors.h"

namespace tn = musegadgets::noise::core;
using Bytes = std::vector<uint8_t>;

static void fail_at(const char *file, int line, const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "%s:%d: ", file, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) fail_at(__FILE__, __LINE__, __VA_ARGS__);   \
    } while (0)

static Bytes hex(const char *text) {
    Bytes out;
    size_t len = strlen(text);
    CHECK(len % 2 == 0, "odd hex length");
    for (size_t i = 0; i < len; i += 2) {
        unsigned value = 0;
        CHECK(sscanf(text + i, "%2x", &value) == 1, "bad hex");
        out.push_back(static_cast<uint8_t>(value));
    }
    return out;
}

static std::string to_hex(const uint8_t *data, size_t len) {
    static const char *digits = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < len; i++) {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 15]);
    }
    return out;
}

static std::string to_hex(const Bytes &b) { return to_hex(b.data(), b.size()); }

static Bytes concat(const Bytes &a, const Bytes &b) {
    Bytes out = a;
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

// ---- Backend with a scripted RNG -------------------------------------------

// With both initiator keypairs injected, the client nonce is the handshake's
// only random draw; anything else fails the test.
class ScriptedBackend final : public tn::CryptoBackend {
 public:
    explicit ScriptedBackend(tn::PsaCryptoBackend &inner) : inner_(inner) {}

    void script(std::vector<Bytes> draws) {
        script_ = std::move(draws);
        draws_ = 0;
    }
    size_t draws() const { return draws_; }

    tn::Status Random(tn::ByteSpan out) noexcept override {
        if (draws_ >= script_.size() || script_[draws_].size() != out.size()) {
            draws_++;
            return tn::Status::Internal();
        }
        memcpy(out.data(), script_[draws_].data(), out.size());
        draws_++;
        return tn::OkStatus();
    }
    tn::Status X25519GenerateKeypair(tn::ByteSpan priv, tn::ByteSpan pub) noexcept override {
        return inner_.X25519GenerateKeypair(priv, pub);
    }
    tn::Status X25519PublicFromPrivate(tn::ConstByteSpan priv, tn::ByteSpan pub) noexcept override {
        return inner_.X25519PublicFromPrivate(priv, pub);
    }
    tn::Status X25519Dh(tn::ConstByteSpan priv, tn::ConstByteSpan peer,
                        tn::ByteSpan shared) noexcept override {
        return inner_.X25519Dh(priv, peer, shared);
    }
    tn::Status Sha256(tn::ConstByteSpan data, tn::ByteSpan digest) noexcept override {
        return inner_.Sha256(data, digest);
    }
    tn::Status Sha256Concat(tn::ConstByteSpan a, tn::ConstByteSpan b,
                            tn::ByteSpan digest) noexcept override {
        return inner_.Sha256Concat(a, b, digest);
    }
    tn::Status HmacSha256(tn::ConstByteSpan key, tn::Span<const tn::ConstByteSpan> inputs,
                          tn::ByteSpan digest) noexcept override {
        return inner_.HmacSha256(key, inputs, digest);
    }
    tn::Status HkdfSha256(tn::ConstByteSpan salt, tn::ConstByteSpan ikm, tn::ConstByteSpan info,
                          tn::Span<tn::ByteSpan> outputs) noexcept override {
        return inner_.HkdfSha256(salt, ikm, info, outputs);
    }
    tn::Status Aes256GcmSeal(tn::ConstByteSpan key, tn::ConstByteSpan nonce, tn::ConstByteSpan aad,
                             tn::ConstByteSpan plaintext, tn::ByteSpan out) noexcept override {
        return inner_.Aes256GcmSeal(key, nonce, aad, plaintext, out);
    }
    tn::Status Aes256GcmOpen(tn::ConstByteSpan key, tn::ConstByteSpan nonce, tn::ConstByteSpan aad,
                             tn::ConstByteSpan ciphertext, tn::ByteSpan out) noexcept override {
        return inner_.Aes256GcmOpen(key, nonce, aad, ciphertext, out);
    }

 private:
    tn::PsaCryptoBackend &inner_;
    std::vector<Bytes> script_;
    size_t draws_ = 0;
};

static tn::PsaCryptoBackend g_psa;

// ---- In-test Noise_XX_25519_AESGCM_SHA256 responder --------------------------

class Responder {
 public:
    Responder(const Bytes &static_priv, const Bytes &ephemeral_priv)
        : s_priv_(static_priv), e_priv_(ephemeral_priv) {
        s_pub_ = public_of(s_priv_);
        e_pub_ = public_of(e_priv_);
        const char *name = "Noise_XX_25519_AESGCM_SHA256";
        h_.fill(0);
        memcpy(h_.data(), name, strlen(name));
        ck_ = h_;
        mix_hash(Bytes());  // empty prologue
    }

    void read_msg1(const Bytes &msg1) {
        CHECK(msg1.size() >= 32, "msg1 too short");
        re_.assign(msg1.begin(), msg1.begin() + 32);
        mix_hash(re_);
        payload1_.assign(msg1.begin() + 32, msg1.end());
        mix_hash(payload1_);
        h1_ = h();
    }

    Bytes write_msg2(const Bytes &payload) {
        Bytes out = e_pub_;
        mix_hash(e_pub_);
        mix_key(dh(e_priv_, re_));
        out = concat(out, encrypt_and_hash(s_pub_));
        mix_key(dh(s_priv_, re_));
        out = concat(out, encrypt_and_hash(payload));
        h2_ = h();
        return out;
    }

    // False when msg3 does not decrypt.
    bool read_msg3(const Bytes &msg3, Bytes *payload) {
        if (msg3.size() < 48 + 16) return false;
        Bytes rs;
        if (!decrypt_and_hash(Bytes(msg3.begin(), msg3.begin() + 48), &rs)) return false;
        mix_key(dh(e_priv_, rs));
        if (!decrypt_and_hash(Bytes(msg3.begin() + 48, msg3.end()), payload)) return false;
        final_ = h();
        return true;
    }

    Bytes h() const { return Bytes(h_.begin(), h_.end()); }
    const Bytes &h1() const { return h1_; }
    const Bytes &h2() const { return h2_; }
    const Bytes &final_hash() const { return final_; }
    const Bytes &payload1() const { return payload1_; }
    const Bytes &static_public() const { return s_pub_; }

 private:
    static Bytes public_of(const Bytes &priv) {
        Bytes pub(32);
        CHECK(g_psa.X25519PublicFromPrivate(tn::ConstByteSpan(priv.data(), priv.size()),
                                            tn::ByteSpan(pub.data(), pub.size())).ok(),
              "X25519 public");
        return pub;
    }
    static Bytes dh(const Bytes &priv, const Bytes &pub) {
        Bytes shared(32);
        CHECK(g_psa.X25519Dh(tn::ConstByteSpan(priv.data(), priv.size()),
                             tn::ConstByteSpan(pub.data(), pub.size()),
                             tn::ByteSpan(shared.data(), shared.size())).ok(),
              "X25519 DH");
        return shared;
    }
    void mix_hash(const Bytes &data) {
        std::array<uint8_t, 32> next{};
        CHECK(g_psa.Sha256Concat(tn::ConstByteSpan(h_), tn::ConstByteSpan(data.data(), data.size()),
                                 tn::ByteSpan(next)).ok(),
              "SHA-256");
        h_ = next;
    }
    void mix_key(const Bytes &ikm) {
        std::array<uint8_t, 32> ck{}, k{};
        tn::ByteSpan outputs[2] = {tn::ByteSpan(ck), tn::ByteSpan(k)};
        CHECK(g_psa.HkdfSha256(tn::ConstByteSpan(ck_), tn::ConstByteSpan(ikm.data(), ikm.size()),
                               tn::ConstByteSpan(), tn::Span<tn::ByteSpan>(outputs, 2)).ok(),
              "HKDF");
        ck_ = ck;
        k_ = k;
        n_ = 0;
    }
    std::array<uint8_t, 12> nonce() const {
        std::array<uint8_t, 12> out{};
        for (int i = 0; i < 8; i++) out[4 + i] = static_cast<uint8_t>(n_ >> (56 - 8 * i));
        return out;
    }
    Bytes encrypt_and_hash(const Bytes &plaintext) {
        Bytes out(plaintext.size() + 16);
        auto iv = nonce();
        CHECK(g_psa.Aes256GcmSeal(tn::ConstByteSpan(k_), tn::ConstByteSpan(iv), tn::ConstByteSpan(h_),
                                  tn::ConstByteSpan(plaintext.data(), plaintext.size()),
                                  tn::ByteSpan(out.data(), out.size())).ok(),
              "AES-GCM seal");
        n_++;
        mix_hash(out);
        return out;
    }
    bool decrypt_and_hash(const Bytes &ciphertext, Bytes *plaintext) {
        plaintext->assign(ciphertext.size() - 16, 0);
        auto iv = nonce();
        bool ok = g_psa.Aes256GcmOpen(tn::ConstByteSpan(k_), tn::ConstByteSpan(iv), tn::ConstByteSpan(h_),
                                      tn::ConstByteSpan(ciphertext.data(), ciphertext.size()),
                                      tn::ByteSpan(plaintext->data(), plaintext->size())).ok();
        if (!ok) return false;
        n_++;
        mix_hash(ciphertext);
        return true;
    }

    Bytes s_priv_, e_priv_, s_pub_, e_pub_, re_, payload1_;
    std::array<uint8_t, 32> h_{}, ck_{}, k_{};
    uint64_t n_ = 0;
    Bytes h1_, h2_, final_;
};

// NoiseHandshakeMessage2 in prost's field order.
struct Msg2Fields {
    bool has_attestation = true;
    Bytes attestation;
    int state = 2;  // < 0: absent
    bool has_vm_nonce = true;
    Bytes vm_nonce;
    bool has_vm_proof = true;
    Bytes vm_proof;
    bool hardware_binding = false;
};

static void put_varint(Bytes *out, uint64_t v) {
    while (v >= 0x80) {
        out->push_back(static_cast<uint8_t>(v | 0x80));
        v >>= 7;
    }
    out->push_back(static_cast<uint8_t>(v));
}

static void put_bytes(Bytes *out, uint8_t tag, const Bytes &value) {
    out->push_back(tag);
    put_varint(out, value.size());
    out->insert(out->end(), value.begin(), value.end());
}

static Bytes encode_msg2(const Msg2Fields &f) {
    Bytes out;
    if (f.has_attestation) put_bytes(&out, 0x0a, f.attestation);
    if (f.state >= 0) {
        out.push_back(0x10);
        put_varint(&out, static_cast<uint64_t>(f.state));
    }
    if (f.has_vm_nonce) put_bytes(&out, 0x1a, f.vm_nonce);
    if (f.has_vm_proof) put_bytes(&out, 0x22, f.vm_proof);
    if (f.hardware_binding) {
        Bytes inner;
        put_bytes(&inner, 0x0a, Bytes(16, 0x77));
        put_bytes(&inner, 0x12, Bytes(32, 0x78));
        put_bytes(&out, 0x2a, inner);
    }
    return out;
}

static Bytes device_vm_proof(const Bytes &key, const Bytes &key_id, const Bytes &h1,
                             const Bytes &client_nonce, const Bytes &vm_nonce) {
    Bytes proof(32);
    CHECK(tn::ComputeDeviceVmProof(
              g_psa, tn::ConstByteSpan(key.data(), key.size()),
              tn::DeviceAuthProofContext{tn::ConstByteSpan(key_id.data(), key_id.size()),
                                         tn::ConstByteSpan(h1.data(), h1.size()),
                                         tn::ConstByteSpan(client_nonce.data(), client_nonce.size()),
                                         tn::ConstByteSpan(vm_nonce.data(), vm_nonce.size())},
              tn::ByteSpan(proof.data(), proof.size())).ok(),
          "vm proof");
    return proof;
}

static Bytes device_client_proof(const Bytes &key, const Bytes &key_id, const Bytes &h2,
                                 const Bytes &client_nonce, const Bytes &vm_nonce) {
    Bytes proof(32);
    CHECK(tn::ComputeDeviceClientProof(
              g_psa, tn::ConstByteSpan(key.data(), key.size()),
              tn::DeviceAuthProofContext{tn::ConstByteSpan(key_id.data(), key_id.size()),
                                         tn::ConstByteSpan(h2.data(), h2.size()),
                                         tn::ConstByteSpan(client_nonce.data(), client_nonce.size()),
                                         tn::ConstByteSpan(vm_nonce.data(), vm_nonce.size())},
              tn::ByteSpan(proof.data(), proof.size())).ok(),
          "client proof");
    return proof;
}

// ---- Transcript cases --------------------------------------------------------

struct Case {
    std::string name;
    Bytes initiator_static_private, initiator_static_public;
    Bytes initiator_ephemeral_private, initiator_ephemeral_public;
    Bytes responder_static_private, responder_static_public, responder_ephemeral_private;
    Bytes device_key, key_id, client_nonce, vm_nonce, attestation;
    Bytes msg1_payload, msg1_wire, h1, device_vm_proof, msg2_payload, msg2_wire;
    Bytes msg2_ws_header, h2, device_client_proof, msg3_payload, msg3_wire, final_hash;
};

static std::vector<Case> load_cases() {
    std::vector<Case> cases;
    for (const auto &v : kTranscriptCases) {
        Case c;
        c.name = v.name;
        c.initiator_static_private = hex(v.initiator_static_private_hex);
        c.initiator_static_public = hex(v.initiator_static_public_hex);
        c.initiator_ephemeral_private = hex(v.initiator_ephemeral_private_hex);
        c.initiator_ephemeral_public = hex(v.initiator_ephemeral_public_hex);
        c.responder_static_private = hex(v.responder_static_private_hex);
        c.responder_static_public = hex(v.responder_static_public_hex);
        c.responder_ephemeral_private = hex(v.responder_ephemeral_private_hex);
        c.device_key = hex(v.device_key_hex);
        c.key_id = hex(v.key_id_hex);
        c.client_nonce = hex(v.client_nonce_hex);
        c.vm_nonce = hex(v.vm_nonce_hex);
        c.attestation = hex(v.attestation_hex);
        c.msg1_payload = hex(v.msg1_payload_hex);
        c.msg1_wire = hex(v.msg1_wire_hex);
        c.h1 = hex(v.h1_hex);
        c.device_vm_proof = hex(v.device_vm_proof_hex);
        c.msg2_payload = hex(v.msg2_payload_hex);
        c.msg2_wire = hex(v.msg2_wire_hex);
        c.msg2_ws_header = hex(v.msg2_ws_server_frame_header_hex);
        c.h2 = hex(v.h2_hex);
        c.device_client_proof = hex(v.device_client_proof_hex);
        c.msg3_payload = hex(v.msg3_payload_hex);
        c.msg3_wire = hex(v.msg3_wire_hex);
        c.final_hash = hex(v.final_handshake_hash_hex);
        cases.push_back(std::move(c));
    }
    CHECK(cases.size() >= 2, "expected the large and small transcript cases");
    return cases;
}

// ---- Message-level fake WebSocket --------------------------------------------

struct FakePeer;

// One scripted server reply to each receive.
struct Reply {
    enum Kind { Message, Close, Eof, Fail } kind = Message;
    Bytes data;          // Message
    uint16_t code = 0;   // Close
};

struct FakePeer {
    std::vector<Bytes> sent;
    std::deque<Reply> replies;
    bool fail_send = false;
    tn::ClientSession *session = nullptr;
    // Added to g_mono_us by each receive (msg2 arriving late).
    int64_t recv_takes_us = 0;
    // Handshake hash when each message went out (h1 for msg1, final for msg3).
    std::vector<Bytes> hash_at_send;
    // Builds msg2 from the msg1 actually sent, when set.
    Responder *responder = nullptr;
    Msg2Fields *responder_fields = nullptr;
    const Case *c = nullptr;
};

static bool fake_send(void *ctx, const uint8_t *data, size_t len) {
    auto *peer = static_cast<FakePeer *>(ctx);
    if (peer->fail_send) return false;
    peer->sent.emplace_back(data, data + len);
    if (peer->session) {
        tn::ConstByteSpan h = peer->session->handshakeHash();
        peer->hash_at_send.emplace_back(h.data(), h.data() + h.size());
    }
    if (peer->responder && peer->sent.size() == 1) {
        peer->responder->read_msg1(peer->sent[0]);
        Msg2Fields &f = *peer->responder_fields;
        if (f.has_vm_proof && f.vm_proof.empty()) {
            f.vm_proof = device_vm_proof(peer->c->device_key, peer->c->key_id,
                                         peer->responder->h1(), peer->c->client_nonce, f.vm_nonce);
        }
        Reply r;
        r.data = peer->responder->write_msg2(encode_msg2(f));
        peer->replies.push_back(r);
    }
    return true;
}

// The monotonic clock the driver reads for its deadline.
static int64_t g_mono_us = 5000000;
static int g_mono_reads;

static int64_t fake_monotonic_us() {
    g_mono_reads++;
    return g_mono_us;
}

static int fake_recv(void *ctx, uint8_t *buf, size_t cap, uint16_t *close_code) {
    auto *peer = static_cast<FakePeer *>(ctx);
    g_mono_us += peer->recv_takes_us;
    if (peer->replies.empty()) return NOISE_DEVICE_KEY_WS_RECV_FAILED;
    Reply r = peer->replies.front();
    peer->replies.pop_front();
    switch (r.kind) {
        case Reply::Message:
            if (r.data.size() > cap) return NOISE_DEVICE_KEY_WS_RECV_FAILED;
            memcpy(buf, r.data.data(), r.data.size());
            return static_cast<int>(r.data.size());
        case Reply::Close:
            *close_code = r.code;
            return NOISE_DEVICE_KEY_WS_RECV_CLOSED;
        case Reply::Eof:
            *close_code = 0;
            return NOISE_DEVICE_KEY_WS_RECV_CLOSED;
        case Reply::Fail:
            break;
    }
    return NOISE_DEVICE_KEY_WS_RECV_FAILED;
}

// ---- Clock and attestation fakes ---------------------------------------------

struct Clock {
    bool trusted = true;
    uint64_t now = 1787184000;
    int calls = 0;
};

static bool fake_now(void *ctx, uint64_t *now) {
    auto *clock = static_cast<Clock *>(ctx);
    clock->calls++;
    if (!clock->trusted) return false;
    *now = clock->now;
    return true;
}

struct FakeVerifier {
    bool accept = true;
    // A rejection the verifier could not decide (local failure), with its label.
    bool local = false;
    const char *reject_label = "binding_mismatch";
    uint64_t authenticated = 1787100000ull;
    int calls = 0;
    Bytes bundle, responder, nonce;
    uint64_t now = 0;
    int64_t deadline_us = -1;
    tn::ClientSession *session = nullptr;
    Bytes hash_at_verify;
};

static void fake_verify(void *ctx, const noise_device_key_attestation_request_t *req,
                        noise_device_key_attestation_result_t *out) {
    auto *v = static_cast<FakeVerifier *>(ctx);
    v->calls++;
    v->bundle.assign(req->bundle, req->bundle + req->bundle_len);
    v->responder.assign(req->responder_static_key, req->responder_static_key + 32);
    v->nonce.assign(req->client_nonce, req->client_nonce + 32);
    v->now = req->now_unix_s;
    v->deadline_us = req->deadline_us;
    if (v->session) {
        tn::ConstByteSpan h = v->session->handshakeHash();
        v->hash_at_verify.assign(h.data(), h.data() + h.size());
    }
    *out = {v->accept, v->accept ? "ok" : v->reject_label, v->accept ? v->authenticated : 0,
            !v->accept && v->local};
}

// ---- Allocation accounting ---------------------------------------------------

static size_t g_allocs, g_frees, g_last_alloc;
static bool g_fail_alloc;

static void *counting_alloc(size_t size) {
    if (g_fail_alloc) return nullptr;
    g_allocs++;
    g_last_alloc = size;
    return malloc(size);
}

static void counting_free(void *p) {
    g_frees++;
    free(p);
}

// ---- Running one handshake ---------------------------------------------------

struct Run {
    ScriptedBackend backend{g_psa};
    tn::ClientSession session{backend};
    FakePeer peer;
    Clock clock;
    FakeVerifier verifier;
    noise_device_key_handshake_params_t params = {};
    noise_device_key_handshake_outcome_t outcome = {};
    Bytes buf = Bytes(70 * 1024);
};

// Session wired to the case's injected keys and RNG; caller adjusts params.
static void prepare(Run &run, const Case &c) {
    run.backend.script({c.client_nonce});
    CHECK(run.session.SetStaticKeypairForTesting(
              tn::ConstByteSpan(c.initiator_static_private.data(), 32),
              tn::ConstByteSpan(c.initiator_static_public.data(), 32)).ok(),
          "static keypair");
    CHECK(run.session.SetEphemeralKeypairForTesting(
              tn::ConstByteSpan(c.initiator_ephemeral_private.data(), 32),
              tn::ConstByteSpan(c.initiator_ephemeral_public.data(), 32)).ok(),
          "ephemeral keypair");
    run.peer.session = &run.session;
    run.verifier.session = &run.session;
    run.params.device_key = c.device_key.data();
    run.params.key_id = c.key_id.data();
    run.params.require_attestation = false;
    run.params.trusted_now = fake_now;
    run.params.time_ctx = &run.clock;
    run.params.verify_attestation = fake_verify;
    run.params.attestation_ctx = &run.verifier;
    run.params.msg_buf = run.buf.data();
    run.params.msg_buf_cap = run.buf.size();
    run.params.max_msg2_payload = NOISE_DEVICE_KEY_MSG2_PAYLOAD_MAX;
    run.params.alloc = counting_alloc;
    run.params.free = counting_free;
}

static noise_device_key_auth_result_t run_handshake(Run &run) {
    noise_device_key_io_t io = {&run.peer, fake_send, fake_recv};
    size_t allocs = g_allocs, frees = g_frees;
    noise_device_key_auth_result_t result =
        noise_device_key_handshake(run.backend, run.session, io, run.params, &run.outcome);
    CHECK(g_allocs - allocs == g_frees - frees, "msg2 scratch leaked");
    CHECK(run.outcome.result == result, "outcome result mismatch");
    CHECK(run.outcome.detail != nullptr, "outcome has no detail");
    return result;
}

#define NEW_RUN(run, backend, c)          \
    Run run;                               \
    ScriptedBackend &backend = run.backend; \
    (void)backend;                         \
    prepare(run, c)

// ---- Tests -------------------------------------------------------------------

static void test_known_answer_vectors() {
    for (const auto &v : kKnownAnswerCases) {
        Bytes key = hex(v.device_key_hex), key_id = hex(v.key_id_hex);
        Bytes h1 = hex(v.h1_hex), h2 = hex(v.h2_hex);
        Bytes cn = hex(v.client_nonce_hex), vn = hex(v.vm_nonce_hex);
        CHECK(to_hex(device_vm_proof(key, key_id, h1, cn, vn)) == v.device_vm_proof_hex,
              "%s: vm proof", v.name);
        CHECK(to_hex(device_client_proof(key, key_id, h2, cn, vn)) == v.device_client_proof_hex,
              "%s: client proof", v.name);
        std::array<uint8_t, tn::kDeviceAuthMessage1PayloadSize> m1{};
        auto e1 = tn::EncodeDeviceAuthMessage1(tn::ConstByteSpan(cn.data(), cn.size()),
                                               tn::ConstByteSpan(key_id.data(), key_id.size()),
                                               tn::ByteSpan(m1));
        CHECK(e1.ok() && to_hex(m1.data(), e1.size()) == v.msg1_payload_hex, "%s: msg1", v.name);
        Bytes proof = hex(v.device_client_proof_hex);
        std::array<uint8_t, tn::kDeviceAuthMessage3PayloadSize> m3{};
        auto e3 = tn::EncodeDeviceAuthMessage3(tn::ConstByteSpan(proof.data(), proof.size()),
                                               tn::ByteSpan(m3));
        CHECK(e3.ok() && to_hex(m3.data(), e3.size()) == v.msg3_payload_hex, "%s: msg3", v.name);
    }
}

static void test_result_helpers() {
    struct {
        uint16_t code;
        noise_device_key_auth_result_t result;
    } codes[] = {
        {4403, NOISE_DEVICE_KEY_AUTH_REJECTED},      {4404, NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN},
        {4410, NOISE_DEVICE_KEY_AUTH_KEY_REVOKED},   {4423, NOISE_DEVICE_KEY_AUTH_STORE_LOCKED},
        {4503, NOISE_DEVICE_KEY_AUTH_UNAVAILABLE},   {1000, NOISE_DEVICE_KEY_AUTH_CLOSED},
        {1011, NOISE_DEVICE_KEY_AUTH_CLOSED},        {4400, NOISE_DEVICE_KEY_AUTH_CLOSED},
        {0, NOISE_DEVICE_KEY_AUTH_CLOSED},
    };
    for (const auto &c : codes) {
        CHECK(noise_device_key_auth_result_for_close_code(c.code) == c.result, "close %u", c.code);
    }
    const uint8_t revoked[] = {0x11, 0x3a, 'r', 'e', 'v'};
    CHECK(noise_device_key_ws_close_code(revoked, sizeof(revoked)) == 4410, "close payload");
    CHECK(noise_device_key_ws_close_code(revoked, 2) == 4410, "code only");
    CHECK(noise_device_key_ws_close_code(revoked, 1) == 0, "one byte");
    CHECK(noise_device_key_ws_close_code(nullptr, 0) == 0, "empty");
    const uint8_t low[] = {0x03, 0xe7};
    CHECK(noise_device_key_ws_close_code(low, 2) == 0, "999 is not a close code");
    const uint8_t high[] = {0x13, 0x88};
    CHECK(noise_device_key_ws_close_code(high, 2) == 0, "5000 is not a close code");

    // Every failure has a distinct ws status that round-trips; network
    // results and OK raise none.
    std::vector<std::string> seen;
    for (int r = NOISE_DEVICE_KEY_AUTH_OK; r <= NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR; r++) {
        auto result = static_cast<noise_device_key_auth_result_t>(r);
        const char *status = noise_device_key_auth_ws_status(result);
        const char *name = noise_device_key_auth_result_name(result);
        CHECK(strcmp(name, "unknown") != 0, "result %d has no name", r);
        if (result == NOISE_DEVICE_KEY_AUTH_OK || result == NOISE_DEVICE_KEY_AUTH_IO_FAILED
            || result == NOISE_DEVICE_KEY_AUTH_CLOSED) {
            CHECK(status == nullptr, "%s must not raise a status", name);
            CHECK(noise_device_key_auth_retry_delay_ms(result, 1) == 0, "%s keeps network backoff", name);
            continue;
        }
        CHECK(status && strncmp(status, "ws_", 3) == 0 && strcmp(status + 3, name) == 0,
              "%s status", name);
        CHECK(std::find(seen.begin(), seen.end(), status) == seen.end(), "duplicate %s", status);
        seen.push_back(status);
        CHECK(noise_device_key_auth_from_ws_status(status) == result, "%s round trip", status);
        CHECK(strlen(status) < 48, "%s does not fit the UI status", status);
        uint32_t first = noise_device_key_auth_retry_delay_ms(result, 1);
        uint32_t second = noise_device_key_auth_retry_delay_ms(result, 2);
        uint32_t capped = noise_device_key_auth_retry_delay_ms(result, 1000);
        CHECK(first > 0 && second == std::min(first * 2, capped) && capped >= first,
              "%s backoff %u/%u/%u", name, first, second, capped);
        CHECK(noise_device_key_auth_retry_delay_ms(result, UINT32_MAX) == capped, "%s cap", name);
    }
    CHECK(noise_device_key_auth_from_ws_status("ws_connected") == NOISE_DEVICE_KEY_AUTH_OK, "not device");
    CHECK(noise_device_key_auth_from_ws_status(nullptr) == NOISE_DEVICE_KEY_AUTH_OK, "null status");
    CHECK(noise_device_key_auth_needs_relink(NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN), "4404 relinks");
    CHECK(noise_device_key_auth_needs_relink(NOISE_DEVICE_KEY_AUTH_KEY_REVOKED), "4410 relinks");
    CHECK(!noise_device_key_auth_needs_relink(NOISE_DEVICE_KEY_AUTH_STORE_LOCKED), "4423 waits");
    CHECK(!noise_device_key_auth_needs_relink(NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH), "proof retries");
    CHECK(noise_device_key_auth_retry_delay_ms(NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED, 1) <= 5000,
          "waiting for SNTP retries quickly");
    CHECK(noise_device_key_auth_retry_delay_ms(NOISE_DEVICE_KEY_AUTH_STORE_LOCKED, 100) <= 5 * 60 * 1000,
          "a locked store keeps polling for the owner's unlock");
}

static void test_time_helpers() {
    CHECK(noise_device_key_time_evaluate(false, 2000000000, 1) == NOISE_DEVICE_KEY_TIME_NOT_SYNCED, "not synced");
    CHECK(noise_device_key_time_evaluate(true, 1700000000, 1787000000) == NOISE_DEVICE_KEY_TIME_BELOW_FLOOR, "below");
    CHECK(noise_device_key_time_evaluate(true, 1787000000, 1787000000) == NOISE_DEVICE_KEY_TIME_TRUSTED, "at floor");
    CHECK(noise_device_key_time_evaluate(true, 1787000001, 1787000000) == NOISE_DEVICE_KEY_TIME_TRUSTED, "above");
    CHECK(noise_device_key_time_next_floor(1000, 1000 + 21599, 21600) == 1000, "small step kept");
    CHECK(noise_device_key_time_next_floor(1000, 1000 + 21600, 21600) == 1000 + 21600, "step taken");
    CHECK(noise_device_key_time_next_floor(5000, 4000, 1) == 5000, "never moves back");
    CHECK(strcmp(noise_device_key_time_status_name(NOISE_DEVICE_KEY_TIME_TRUSTED), "trusted") == 0, "name");
    CHECK(strcmp(noise_device_key_time_status_name(NOISE_DEVICE_KEY_TIME_NOT_SYNCED), "not_synced") == 0, "name");
    CHECK(strcmp(noise_device_key_time_status_name(NOISE_DEVICE_KEY_TIME_BELOW_FLOOR), "below_floor") == 0, "name");
}

// The floor (noise_device_key_time.h) is a lower bound on real time that advances with the
// monotonic clock, so an SNTP server that freezes the clock cannot keep a
// replayed revocation list fresh.
static void test_time_floor() {
    const int64_t kSec = 1000000, kHour = 3600 * kSec, kDay = 24 * kHour;
    const uint64_t build = 1786000000, t0 = 1787000000;

    noise_device_key_time_state_t st = noise_device_key_time_state_boot(build, 0, 0, 5 * kSec);
    CHECK(noise_device_key_time_state_floor(&st, 5 * kSec) == build, "boot floor is the build floor");
    st = noise_device_key_time_state_boot(build, t0, 0, 5 * kSec);
    CHECK(noise_device_key_time_state_floor(&st, 0) == t0, "a saved floor beats the build floor");
    CHECK(noise_device_key_time_state_floor(&st, 5 * kSec + kDay) == t0 + 86400 - 86,
          "a day of uptime advances the floor a day, less the drift allowance");

    // Evidence raises the floor only when it is later than the advancing floor.
    st = noise_device_key_time_state_boot(build, t0, 0, 0);
    noise_device_key_time_state_note(&st, t0 + 100, kHour);
    CHECK(noise_device_key_time_state_floor(&st, kHour) == t0 + 3597, "older evidence ignored: %llu",
          (unsigned long long)noise_device_key_time_state_floor(&st, kHour));
    noise_device_key_time_state_note(&st, t0 + 7200, kHour);
    CHECK(noise_device_key_time_state_floor(&st, kHour) == t0 + 7200, "newer evidence taken");
    CHECK(noise_device_key_time_state_floor(&st, 2 * kHour) == t0 + 7200 + 3597, "and advances from there");

    // Saving: due at boot when nothing (or less) is saved, then once per hour
    // of advance, from uptime alone.
    st = noise_device_key_time_state_boot(build, 0, 0, 0);
    uint64_t saved = 0;
    CHECK(noise_device_key_time_state_persist_due(&st, 0, &saved) && saved == build, "first save");
    CHECK(!noise_device_key_time_state_persist_due(&st, kHour, &saved), "not yet: drift allowance");
    CHECK(noise_device_key_time_state_persist_due(&st, kHour + 4 * kSec, &saved) && saved == build + 3601,
          "an hour of advance is saved without new evidence: %llu", (unsigned long long)saved);
    CHECK(!noise_device_key_time_state_persist_due(&st, kHour + 5 * kSec, &saved), "once");
    noise_device_key_time_state_note(&st, build + 90000, 2 * kHour);
    CHECK(noise_device_key_time_state_persist_due(&st, 2 * kHour, &saved) && saved == build + 90000,
          "evidence a persist step ahead is saved at once");
    // A reboot resumes from what was saved.
    noise_device_key_time_state_t rebooted = noise_device_key_time_state_boot(build, saved, 0, 3 * kSec);
    CHECK(noise_device_key_time_state_floor(&rebooted, 3 * kSec) == build + 90000, "reboot keeps the floor");

    // SNTP freezes just after the device verified evidence authenticated at t0:
    // within the hour the clock reads below the floor and attested sessions stop.
    st = noise_device_key_time_state_boot(build, 0, 0, 0);
    noise_device_key_time_state_note(&st, t0, 0);
    const uint64_t frozen = t0 + 600;
    CHECK(noise_device_key_time_evaluate(true, frozen, noise_device_key_time_state_floor(&st, 10 * 60 * kSec))
              == NOISE_DEVICE_KEY_TIME_TRUSTED, "not distinguishable yet");
    CHECK(noise_device_key_time_evaluate(true, frozen, noise_device_key_time_state_floor(&st, kHour))
              == NOISE_DEVICE_KEY_TIME_BELOW_FLOOR, "a frozen clock falls below the floor");
    // Any clock the device still trusts after 25 h of uptime makes the t0
    // list older than the verifier's 24 h revocation window.
    uint64_t floor_25h = noise_device_key_time_state_floor(&st, 25 * kHour);
    CHECK(floor_25h > t0 + 86400, "replay window bounded by uptime: floor %llu",
          (unsigned long long)floor_25h);

    // An honest clock is never below the floor, even with esp_timer running
    // 500 ppm fast for 30 days.
    st = noise_device_key_time_state_boot(build, 0, 0, 0);
    noise_device_key_time_state_note(&st, t0, 0);
    for (int64_t real_s = 0; real_s <= 30 * 86400; real_s += 3571) {
        int64_t mono = real_s * kSec + real_s * kSec / 2000;
        CHECK(noise_device_key_time_evaluate(true, t0 + static_cast<uint64_t>(real_s),
                                 noise_device_key_time_state_floor(&st, mono)) == NOISE_DEVICE_KEY_TIME_TRUSTED,
              "honest clock rejected at +%lld s", static_cast<long long>(real_s));
    }

    // The RTC copy counts only when intact: power-on garbage, a torn write
    // and another image's data are all ignored.
    noise_device_key_time_retained_t retained;
    memset(&retained, 0, sizeof(retained));
    CHECK(noise_device_key_time_retained_load(&retained) == 0, "zeroed RTC memory holds no floor");
    memset(&retained, 0xa5, sizeof(retained));
    CHECK(noise_device_key_time_retained_load(&retained) == 0, "random RTC memory holds no floor");
    noise_device_key_time_retained_store(&retained, t0 + 5);
    CHECK(noise_device_key_time_retained_load(&retained) == t0 + 5, "retained floor round-trips");
    retained.floor_unix_s = t0 + 99999;
    CHECK(noise_device_key_time_retained_load(&retained) == 0, "a torn retained floor is ignored");
    st = noise_device_key_time_state_boot(build, t0, t0 + 1800, 2 * kSec);
    CHECK(noise_device_key_time_state_floor(&st, 2 * kSec) == t0 + 1800, "a software reset keeps the floor");
    CHECK(!noise_device_key_time_state_persist_due(&st, 2 * kSec, &saved), "and saves it on the usual step");
    st = noise_device_key_time_state_boot(build, t0 + 7200, t0 + 1800, 2 * kSec);
    CHECK(noise_device_key_time_state_floor(&st, 2 * kSec) == t0 + 7200, "an older retained floor loses");

    // A VM that restarts the device (device.ota) every 50 minutes, under the
    // hourly NVS save, cannot hold the floor still: each restart resumes from
    // the retained floor, so 25 h of uptime still passes t0 + 24 h.
    st = noise_device_key_time_state_boot(build, 0, 0, 0);
    noise_device_key_time_state_note(&st, t0, 0);
    CHECK(noise_device_key_time_state_persist_due(&st, 0, &saved) && saved == t0, "evidence saved");
    memset(&retained, 0, sizeof(retained));
    const int64_t cycle = 50 * 60 * kSec;
    for (int i = 0; i < 30; i++) {
        // The shutdown hook (or the minute timer) keeps the RTC copy current.
        noise_device_key_time_retained_store(&retained, noise_device_key_time_state_floor(&st, cycle));
        (void)noise_device_key_time_state_persist_due(&st, cycle, &saved);
        st = noise_device_key_time_state_boot(build, saved, noise_device_key_time_retained_load(&retained), 0);
    }
    uint64_t floor_restarted = noise_device_key_time_state_floor(&st, 0);
    CHECK(floor_restarted > t0 + 86400, "restarts held the floor at %llu (t0 %llu)",
          (unsigned long long)floor_restarted, (unsigned long long)t0);
    CHECK(saved + NOISE_DEVICE_KEY_TIME_PERSIST_STEP_S > floor_restarted, "and NVS keeps up: %llu",
          (unsigned long long)saved);
}

static void test_responder_reproduces_transcript(const Case &c) {
    Responder r(c.responder_static_private, c.responder_ephemeral_private);
    r.read_msg1(c.msg1_wire);
    CHECK(r.h1() == c.h1, "%s: responder h1", c.name.c_str());
    CHECK(r.payload1() == c.msg1_payload, "%s: msg1 payload", c.name.c_str());
    Msg2Fields f;
    f.attestation = c.attestation;
    f.vm_nonce = c.vm_nonce;
    f.vm_proof = device_vm_proof(c.device_key, c.key_id, r.h1(), c.client_nonce, c.vm_nonce);
    CHECK(f.vm_proof == c.device_vm_proof, "%s: vm proof", c.name.c_str());
    CHECK(encode_msg2(f) == c.msg2_payload, "%s: msg2 payload encoding", c.name.c_str());
    CHECK(r.write_msg2(encode_msg2(f)) == c.msg2_wire, "%s: msg2 wire", c.name.c_str());
    CHECK(r.h2() == c.h2, "%s: h2", c.name.c_str());
    Bytes payload3;
    CHECK(r.read_msg3(c.msg3_wire, &payload3), "%s: msg3 decrypt", c.name.c_str());
    CHECK(payload3 == c.msg3_payload, "%s: msg3 payload", c.name.c_str());
    CHECK(r.final_hash() == c.final_hash, "%s: final hash", c.name.c_str());
}

// The recorded msg2 replayed to the firmware handshake: byte-identical msg1
// and msg3, the transcript's h1/h2/final hash, one RNG draw, and when the VM
// must attest the verifier sees exactly the attestation, responder key and nonce.
static void test_replay(const Case &c, bool attested) {
    NEW_RUN(run, backend, c);
    run.params.require_attestation = attested;
    run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
    size_t allocs = g_allocs;
    CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_OK, "%s: replay failed: %s", c.name.c_str(),
          run.outcome.detail);
    CHECK(run.peer.sent.size() == 2, "%s: sent %zu messages", c.name.c_str(), run.peer.sent.size());
    CHECK(run.peer.sent[0] == c.msg1_wire, "%s: msg1 %s", c.name.c_str(),
          to_hex(run.peer.sent[0]).c_str());
    CHECK(run.peer.sent[1] == c.msg3_wire, "%s: msg3 %s", c.name.c_str(),
          to_hex(run.peer.sent[1]).c_str());
    CHECK(run.peer.hash_at_send[0] == c.h1, "%s: h1", c.name.c_str());
    // The initiator wipes its handshake hash once established, so the final
    // hash is checked from the responder's side of what was sent.
    Responder responder(c.responder_static_private, c.responder_ephemeral_private);
    responder.read_msg1(run.peer.sent[0]);
    CHECK(responder.write_msg2(c.msg2_payload) == c.msg2_wire, "%s: responder msg2",
          c.name.c_str());
    Bytes payload3;
    CHECK(responder.read_msg3(run.peer.sent[1], &payload3) && payload3 == c.msg3_payload,
          "%s: responder reads msg3", c.name.c_str());
    CHECK(responder.final_hash() == c.final_hash, "%s: final hash", c.name.c_str());
    CHECK(backend.draws() == 1, "%s: %zu RNG draws", c.name.c_str(), backend.draws());
    CHECK(run.session.isEstablished(), "%s: session not established", c.name.c_str());
    CHECK(g_allocs - allocs == 1 && g_last_alloc == c.msg2_payload.size(),
          "%s: msg2 scratch must be one separate buffer of the payload size", c.name.c_str());
    if (attested) {
        CHECK(run.verifier.calls == 1, "%s: verifier calls", c.name.c_str());
        CHECK(run.verifier.bundle == c.attestation, "%s: bundle", c.name.c_str());
        CHECK(run.verifier.responder == c.responder_static_public, "%s: responder key",
              c.name.c_str());
        CHECK(run.verifier.nonce == c.client_nonce, "%s: nonce", c.name.c_str());
        CHECK(run.verifier.now == run.clock.now, "%s: now", c.name.c_str());
        CHECK(run.verifier.hash_at_verify == c.h2, "%s: verified before msg3 (h2)",
              c.name.c_str());
        CHECK(run.outcome.attested && run.outcome.authenticated_unix_s == 1787100000ull,
              "%s: attested outcome", c.name.c_str());
    } else {
        CHECK(run.verifier.calls == 0 && run.clock.calls == 0, "%s: SVM needs no attestation",
              c.name.c_str());
        CHECK(!run.outcome.attested, "%s: SVM not attested", c.name.c_str());
    }
}

// msg2 from the in-test responder with one field changed; the handshake must
// fail with `expected` and never send msg3.
static void expect_msg2(const Case &c, const char *label, Msg2Fields fields,
                        noise_device_key_auth_result_t expected, const Bytes *device_key = nullptr,
                        bool tamper = false) {
    NEW_RUN(run, backend, c);
    if (device_key) run.params.device_key = device_key->data();
    Responder responder(c.responder_static_private, c.responder_ephemeral_private);
    if (!tamper) {
        run.peer.responder = &responder;
        run.peer.responder_fields = &fields;
        run.peer.c = &c;
    } else {
        Bytes msg2 = c.msg2_wire;
        msg2[msg2.size() - 20] ^= 0x01;
        run.peer.replies.push_back({Reply::Message, msg2, 0});
    }
    noise_device_key_auth_result_t result = run_handshake(run);
    CHECK(result == expected, "%s: got %s (%s), want %s", label, noise_device_key_auth_result_name(result),
          run.outcome.detail, noise_device_key_auth_result_name(expected));
    CHECK(run.peer.sent.size() == 1, "%s: msg3 must not be sent", label);
    CHECK(!run.session.isEstablished(), "%s: session established", label);
}

static void test_msg2_negatives(const Case &c) {
    Msg2Fields base;
    base.attestation = c.attestation;
    base.vm_nonce = c.vm_nonce;

    // Positive control through the responder (a fresh proof over the live h1).
    {
        NEW_RUN(run, backend, c);
        Responder responder(c.responder_static_private, c.responder_ephemeral_private);
        Msg2Fields fields = base;
        run.peer.responder = &responder;
        run.peer.responder_fields = &fields;
        run.peer.c = &c;
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_OK, "responder control: %s",
              run.outcome.detail);
        Bytes payload3;
        CHECK(responder.read_msg3(run.peer.sent[1], &payload3), "responder reads msg3");
        Bytes proof = device_client_proof(c.device_key, c.key_id, responder.h2(), c.client_nonce,
                                          c.vm_nonce);
        CHECK(payload3 == concat(Bytes{0x1a, 0x20}, proof), "client proof over h2");
    }

    Bytes wrong_key = c.device_key;
    wrong_key[0] ^= 0x80;
    expect_msg2(c, "wrong device key", base, NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH, &wrong_key);

    Msg2Fields wrong_proof = base;
    wrong_proof.vm_proof = Bytes(32, 0x99);
    expect_msg2(c, "wrong vm_proof", wrong_proof, NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH);

    Msg2Fields unprovisioned = base;
    unprovisioned.state = 1;
    expect_msg2(c, "state UNPROVISIONED", unprovisioned, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID);

    Msg2Fields no_state = base;
    no_state.state = -1;
    expect_msg2(c, "state absent", no_state, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID);

    Msg2Fields no_proof = base;
    no_proof.has_vm_proof = false;
    expect_msg2(c, "missing vm_proof", no_proof, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID);

    Msg2Fields short_proof = base;
    short_proof.vm_proof = Bytes(31, 0x01);
    expect_msg2(c, "31-byte vm_proof", short_proof, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID);

    Msg2Fields no_nonce = base;
    no_nonce.has_vm_nonce = false;
    no_nonce.vm_proof = Bytes(32, 0x01);
    expect_msg2(c, "missing vm_nonce", no_nonce, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID);

    Msg2Fields no_attestation = base;
    no_attestation.has_attestation = false;
    expect_msg2(c, "missing attestation", no_attestation, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID);

    Msg2Fields chip = base;
    chip.hardware_binding = true;
    expect_msg2(c, "hardware binding", chip, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID);

    expect_msg2(c, "tampered msg2", base, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID, nullptr, true);
}

static void test_attestation_failures(const Case &c) {
    {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.verifier.accept = false;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED, "rejected bundle");
        CHECK(strcmp(run.outcome.detail, "binding_mismatch") == 0, "label");
        CHECK(run.peer.sent.size() == 1 && !run.outcome.attested, "no msg3");
    }
    {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.clock.trusted = false;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED, "untrusted time");
        CHECK(run.verifier.calls == 0 && run.peer.sent.size() == 1, "no verify, no msg3");
    }
    {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.params.verify_attestation = nullptr;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED, "no verifier compiled");
        CHECK(run.peer.sent.size() == 1, "no msg3 without a verifier");
    }
    {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.params.trusted_now = nullptr;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED, "no clock");
    }
    // A revocation timestamp a little ahead of our clock (within the
    // verifier's skew) must not become a floor above our own clock.
    {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.verifier.authenticated = run.clock.now + 200;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_OK, "future timestamp");
        CHECK(run.outcome.authenticated_unix_s == run.clock.now, "floor capped at our clock");
    }
    // A bad VM proof is caught before attestation is even considered.
    {
        NEW_RUN(run, backend, c);
        Bytes wrong = c.device_key;
        wrong[31] ^= 1;
        run.params.device_key = wrong.data();
        run.params.require_attestation = true;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH, "proof first");
        CHECK(run.verifier.calls == 0 && run.clock.calls == 0, "verifier not reached");
    }
}

// ---- Local failures are not attestation verdicts -----------------------------

// A verifier that could not run or finish (the product's verifier reports these
// as local) is a LOCAL_ERROR with its label, never the attestation alarm.
static void test_local_attestation_failures(const Case &c) {
    // Through the handshake: LOCAL_ERROR with the label, never the
    // attestation alarm, and still no msg3.
    for (const char *label : {"worker_unavailable", "out_of_memory", "crypto_out_of_memory",
                              "deadline_exceeded", "cancelled", "worker_busy"}) {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.verifier.accept = false;
        run.verifier.local = true;
        run.verifier.reject_label = label;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        noise_device_key_auth_result_t result = run_handshake(run);
        CHECK(result == NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "%s: got %s", label,
              noise_device_key_auth_result_name(result));
        CHECK(strcmp(run.outcome.detail, label) == 0, "%s: detail %s", label, run.outcome.detail);
        CHECK(run.peer.sent.size() == 1 && !run.outcome.attested, "%s: no msg3", label);
        CHECK(run.outcome.authenticated_unix_s == 0, "%s: no time evidence", label);
    }
    CHECK(noise_device_key_auth_retry_delay_ms(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, 6)
              < noise_device_key_auth_retry_delay_ms(NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED, 6),
          "a local failure must not take the attestation backoff");
}

// ---- The handshake deadline ---------------------------------------------------

static void test_handshake_deadline(const Case &c) {
    const int64_t timeout_us = static_cast<int64_t>(NOISE_DEVICE_KEY_HANDSHAKE_TIMEOUT_MS) * 1000;
    CHECK(timeout_us == 10 * 1000 * 1000, "the server allows 10 s from msg1 to msg3");
    {
        // No clock: no deadline is passed on.
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_OK, "no clock: %s", run.outcome.detail);
        CHECK(run.verifier.deadline_us == 0, "deadline without a clock");
    }
    // The deadline counts from msg1, not from msg2's arrival.
    for (int64_t msg2_after : {int64_t(0), int64_t(3000000), timeout_us - 1}) {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.params.monotonic_us = fake_monotonic_us;
        run.peer.recv_takes_us = msg2_after;
        g_mono_us = 7000000;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_OK, "msg2 after %lld us: %s",
              (long long)msg2_after, run.outcome.detail);
        CHECK(run.verifier.calls == 1 && run.verifier.deadline_us == 7000000 + timeout_us,
              "deadline %lld", (long long)run.verifier.deadline_us);
        CHECK(run.peer.sent.size() == 2, "msg3 sent");
    }
    // msg2 at or past the deadline: the check is not started.
    for (int64_t msg2_after : {timeout_us, timeout_us + 5000000}) {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.params.monotonic_us = fake_monotonic_us;
        run.peer.recv_takes_us = msg2_after;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        noise_device_key_auth_result_t result = run_handshake(run);
        CHECK(result == NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "late msg2: %s",
              noise_device_key_auth_result_name(result));
        CHECK(strcmp(run.outcome.detail, "deadline_exceeded") == 0, "detail %s",
              run.outcome.detail);
        CHECK(run.verifier.calls == 0 && run.peer.sent.size() == 1 && !run.outcome.attested,
              "no verification and no msg3 after the deadline");
        CHECK(!noise_device_key_auth_needs_relink(result), "a missed deadline is not a relink");
    }
    {
        // An SVM has nothing slow to verify: msg3 goes out, the server decides.
        NEW_RUN(run, backend, c);
        run.params.monotonic_us = fake_monotonic_us;
        run.peer.recv_takes_us = 2 * timeout_us;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_OK, "svm: %s", run.outcome.detail);
        CHECK(run.peer.sent.size() == 2, "svm msg3");
    }
    {
        // The worker's own deadline result is local too.
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.params.monotonic_us = fake_monotonic_us;
        run.verifier.accept = false;
        run.verifier.local = true;
        run.verifier.reject_label = "deadline_exceeded";
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "worker deadline");
        CHECK(run.peer.sent.size() == 1, "no msg3 after the worker's deadline");
    }
}

static void test_close_codes_and_io(const Case &c) {
    struct {
        Reply reply;
        noise_device_key_auth_result_t expected;
    } cases[] = {
        {{Reply::Close, {}, 4404}, NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN},
        {{Reply::Close, {}, 4423}, NOISE_DEVICE_KEY_AUTH_STORE_LOCKED},
        {{Reply::Close, {}, 4503}, NOISE_DEVICE_KEY_AUTH_UNAVAILABLE},
        {{Reply::Close, {}, 4403}, NOISE_DEVICE_KEY_AUTH_REJECTED},
        {{Reply::Close, {}, 4410}, NOISE_DEVICE_KEY_AUTH_KEY_REVOKED},
        {{Reply::Close, {}, 1000}, NOISE_DEVICE_KEY_AUTH_CLOSED},
        {{Reply::Eof, {}, 0}, NOISE_DEVICE_KEY_AUTH_CLOSED},
        {{Reply::Fail, {}, 0}, NOISE_DEVICE_KEY_AUTH_IO_FAILED},
        {{Reply::Message, Bytes(95, 0x01), 0}, NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID},
    };
    for (const auto &k : cases) {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.peer.replies.push_back(k.reply);
        noise_device_key_auth_result_t result = run_handshake(run);
        CHECK(result == k.expected, "reply kind %d code %u: got %s", k.reply.kind, k.reply.code,
              noise_device_key_auth_result_name(result));
        CHECK(run.outcome.close_code == (k.reply.kind == Reply::Close ? k.reply.code : 0),
              "close code recorded");
        CHECK(run.peer.sent.size() == 1, "only msg1 sent");
    }
    {
        NEW_RUN(run, backend, c);
        run.peer.fail_send = true;
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_IO_FAILED, "msg1 send failure");
    }
}

static void test_limits(const Case &c) {
    {
        NEW_RUN(run, backend, c);
        run.params.max_msg2_payload = c.msg2_payload.size() - 1;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        size_t allocs = g_allocs;
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID, "msg2 over the limit");
        CHECK(strcmp(run.outcome.detail, "msg2_too_large") == 0, "detail");
        CHECK(g_allocs == allocs, "no allocation for an oversized msg2");
    }
    {
        NEW_RUN(run, backend, c);
        g_fail_alloc = true;
        run.peer.replies.push_back({Reply::Message, c.msg2_wire, 0});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "allocation failure");
        g_fail_alloc = false;
        CHECK(run.peer.sent.size() == 1, "no msg3 without scratch");
    }
    {
        NEW_RUN(run, backend, c);
        run.params.device_key = nullptr;
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "missing key");
        CHECK(run.peer.sent.empty(), "nothing sent without a key");
    }
    {
        NEW_RUN(run, backend, c);
        backend.script({});
        CHECK(run_handshake(run) == NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "RNG failure");
        CHECK(run.peer.sent.empty(), "nothing sent after an RNG failure");
    }
}

// ---- The firmware's own WebSocket code, extracted from noise_control.cpp -----

struct esp_tls_t {
    Bytes in;
    size_t pos = 0;
    bool eof = false;
    Bytes out;
};

#define ESP_TLS_ERR_SSL_WANT_READ (-0x6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-0x6880)
static bool s_running = true;
static bool s_req_too_large;
static int64_t g_now_us;
static int64_t esp_timer_get_time() { return g_now_us; }
static void vTaskDelay(int ticks) { g_now_us += 1000 * (ticks ? ticks : 1); }
static uint32_t esp_random() { return 0x7c3a915eu; }
static ssize_t esp_tls_conn_write(esp_tls_t *tls, const void *data, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    tls->out.insert(tls->out.end(), p, p + len);
    return static_cast<ssize_t>(len);
}
static ssize_t esp_tls_conn_read(esp_tls_t *tls, void *data, size_t len) {
    if (tls->pos >= tls->in.size()) return tls->eof ? 0 : ESP_TLS_ERR_SSL_WANT_READ;
    // Short reads, to exercise reassembly.
    size_t take = std::min({len, tls->in.size() - tls->pos, static_cast<size_t>(700)});
    memcpy(data, tls->in.data() + tls->pos, take);
    tls->pos += take;
    return static_cast<ssize_t>(take);
}
[[maybe_unused]] static const char *TAG = "test";
// The Link session's watchdog (muse_wdt.h): fed by the I/O waits, not watched here.
#define MUSE_WDT_LINK_SESSION 0
[[maybe_unused]] static void muse_wdt_feed(int which) { (void)which; }

#include "ws_mask.h"
#include "noise_ws_io.inc"
#include "noise_ws_frames.inc"
#include "noise_ws_handshake_io.inc"

// Parses the client's masked binary frames.
static std::vector<Bytes> client_frames(const Bytes &out, std::vector<Bytes> *headers) {
    std::vector<Bytes> frames;
    size_t i = 0;
    while (i < out.size()) {
        CHECK(out.size() - i >= 2, "truncated frame");
        CHECK(out[i] == 0x82, "client frame must be FIN|binary, got %02x", out[i]);
        CHECK(out[i + 1] & 0x80, "client frames are masked");
        size_t len = out[i + 1] & 0x7f, hdr = 2;
        if (len == 126) {
            len = (out[i + 2] << 8) | out[i + 3];
            hdr = 4;
        }
        CHECK(len < 127 * 1024, "unexpected frame size");
        headers->emplace_back(out.begin() + i, out.begin() + i + hdr);
        const uint8_t *mask = &out[i + hdr];
        Bytes payload(out.begin() + i + hdr + 4, out.begin() + i + hdr + 4 + len);
        for (size_t k = 0; k < payload.size(); k++) payload[k] ^= mask[k & 3];
        frames.push_back(payload);
        i += hdr + 4 + len;
    }
    return frames;
}

static void test_inplace_websocket_sender() {
    for (size_t len : {0u, 1u, 84u, 98u, 125u, 126u, 512u, 8192u, 49248u}) {
        Bytes expected(len);
        for (size_t i = 0; i < len; ++i) expected[i] = static_cast<uint8_t>(i);
        for (size_t alignment = 0; alignment < 4; ++alignment) {
            // The production sender requires writable header room before the
            // payload, including when its word-wise mask starts unaligned.
            Bytes storage(32 + alignment + len, 0xa5);
            uint8_t *payload = storage.data() + 32 + alignment;
            if (len) memcpy(payload, expected.data(), len);
            esp_tls_t inplace, chunked;
            CHECK(ws_send_frame_inplace(&inplace, payload, len), "in-place send %zu", len);
            CHECK(ws_send_binary(&chunked, expected.data(), len), "chunked send %zu", len);
            CHECK(inplace.out == chunked.out, "identical masked wire bytes %zu/%zu", len, alignment);
            std::vector<Bytes> headers;
            auto frames = client_frames(inplace.out, &headers);
            CHECK(frames.size() == 1 && frames[0] == expected, "in-place payload %zu/%zu", len, alignment);
        }
    }
}

static Bytes server_frame(uint8_t opcode, const Bytes &payload) {
    Bytes f = {static_cast<uint8_t>(0x80 | opcode)};
    if (payload.size() < 126) {
        f.push_back(static_cast<uint8_t>(payload.size()));
    } else {
        f.push_back(126);
        f.push_back(static_cast<uint8_t>(payload.size() >> 8));
        f.push_back(static_cast<uint8_t>(payload.size()));
    }
    return concat(f, payload);
}

// A control frame the gadget wrote: checked to be masked, its payload unmasked with the key it carries.
static Bytes unmask_client_control_frame(const Bytes &out, uint8_t want_first, const char *what) {
    CHECK(out.size() >= 6, "%s: client frame of %zu bytes", what, out.size());
    CHECK(out[0] == want_first, "%s: client frame %02x, want %02x", what, out[0], want_first);
    CHECK(out[1] & 0x80, "%s: client frame %02x is not masked", what, out[0]);
    size_t len = out[1] & 0x7f;
    CHECK(len < 126 && out.size() == 6 + len, "%s: client frame of %zu bytes says %zu", what, out.size(), len);
    Bytes payload(out.begin() + 6, out.end());
    for (size_t k = 0; k < len; k++) payload[k] ^= out[2 + (k & 3)];
    return payload;
}

// A pong carries the MASK bit and a key, as every client frame must (a server fails the connection on an
// unmasked one), from the handshake's receive and the session's.
static void test_pong_replies_are_masked() {
    const Bytes ping = {'a', 'l', 'i', 'v', 'e', '?'};
    {
        esp_tls_t tls;
        tls.in = concat(server_frame(0x9, ping), server_frame(0x2, Bytes{1}));
        uint8_t buf[64];
        CHECK(ws_recv_frame(&tls, buf, sizeof(buf)) == 1, "the frame after the ping");
        CHECK(unmask_client_control_frame(tls.out, 0x8A, "handshake pong") == ping, "handshake pong echoes the ping");
    }
    {
        esp_tls_t tls;
        tls.in = server_frame(0x9, ping);
        uint8_t buf[64];
        CHECK(ws_recv_frame_nonblock(&tls, buf, sizeof(buf)) == -3, "session ping");
        CHECK(unmask_client_control_frame(tls.out, 0x8A, "session pong") == ping, "session pong echoes the ping");
    }
}

static noise_device_key_auth_result_t run_over_websocket(Run &run, esp_tls_t &tls) {
    ws_handshake_io io_ctx = {&tls};
    noise_device_key_io_t io = {&io_ctx, ws_handshake_send, ws_handshake_recv};
    return noise_device_key_handshake(run.backend, run.session, io, run.params, &run.outcome);
}

static void test_replay_through_firmware_websocket(const Case &c) {
    NEW_RUN(run, backend, c);
    run.params.require_attestation = true;
    esp_tls_t tls;
    // A server ping first: the firmware answers it and keeps waiting for msg2.
    tls.in = concat(server_frame(0x9, Bytes{'p'}), server_frame(0x2, c.msg2_wire));
    CHECK(Bytes(tls.in.begin() + 3, tls.in.begin() + 3 + c.msg2_ws_header.size())
              == c.msg2_ws_header,
          "%s: server frame header must match the transcript", c.name.c_str());
    CHECK(run_over_websocket(run, tls) == NOISE_DEVICE_KEY_AUTH_OK, "%s: %s", c.name.c_str(),
          run.outcome.detail);
    std::vector<Bytes> headers;
    // The pong is the second frame on the wire (opcode 0xA); split it off.
    Bytes out = tls.out;
    CHECK(out.size() > 2 + 4 + c.msg1_wire.size(), "nothing written");
    size_t msg1_frame = 2 + 4 + c.msg1_wire.size();
    CHECK(out[msg1_frame] == 0x8A, "%s: pong expected after msg1, got %02x", c.name.c_str(),
          out[msg1_frame]);
    size_t pong_len = 2 + 4 + (out[msg1_frame + 1] & 0x7f);
    out.erase(out.begin() + msg1_frame, out.begin() + msg1_frame + pong_len);
    std::vector<Bytes> frames = client_frames(out, &headers);
    CHECK(frames.size() == 2, "%s: %zu client frames", c.name.c_str(), frames.size());
    CHECK(frames[0] == c.msg1_wire && headers[0] == (Bytes{0x82, 0xd4}), "%s: msg1 frame",
          c.name.c_str());
    CHECK(frames[1] == c.msg3_wire && headers[1] == (Bytes{0x82, 0xe2}), "%s: msg3 frame",
          c.name.c_str());
    CHECK(run.verifier.bundle == c.attestation, "%s: attestation", c.name.c_str());
}

static void test_close_frames_through_firmware_websocket(const Case &c) {
    for (uint16_t code : {4404, 4423, 4503, 4403, 4410, 1001}) {
        NEW_RUN(run, backend, c);
        esp_tls_t tls;
        Bytes reason = {static_cast<uint8_t>(code >> 8), static_cast<uint8_t>(code & 0xff)};
        const char *text = "device key unknown";
        reason.insert(reason.end(), text, text + strlen(text));
        tls.in = server_frame(0x8, reason);
        noise_device_key_auth_result_t result = run_over_websocket(run, tls);
        CHECK(result == noise_device_key_auth_result_for_close_code(code), "close %u -> %s", code,
              noise_device_key_auth_result_name(result));
        CHECK(run.outcome.close_code == code, "close code %u recorded", code);
    }
    {
        NEW_RUN(run, backend, c);
        esp_tls_t tls;
        tls.eof = true;
        CHECK(run_over_websocket(run, tls) == NOISE_DEVICE_KEY_AUTH_CLOSED, "TCP close before msg2");
    }
    {
        NEW_RUN(run, backend, c);
        esp_tls_t tls;  // nothing ever arrives
        CHECK(run_over_websocket(run, tls) == NOISE_DEVICE_KEY_AUTH_IO_FAILED, "msg2 timeout");
    }
    // Oversized in-session frames retain the production terminal-state flag.
    {
        esp_tls_t tls;
        tls.in = server_frame(0x2, Bytes(257, 0x5a));
        uint8_t buf[256];
        s_req_too_large = false;
        CHECK(ws_recv_frame_nonblock(&tls, buf, sizeof(buf)) == -1, "oversized session frame");
        CHECK(s_req_too_large, "oversized session frame records its cause");
    }
    // In-session closes: the event loop's non-blocking receive.
    for (uint16_t code : {4403, 4410, 4503}) {
        esp_tls_t tls;
        tls.in = server_frame(0x8, Bytes{static_cast<uint8_t>(code >> 8),
                                         static_cast<uint8_t>(code & 0xff)});
        uint8_t buf[256];
        s_last_close_code = 0;
        CHECK(ws_recv_frame_nonblock(&tls, buf, sizeof(buf)) == NOISE_DEVICE_KEY_WS_RECV_CLOSED,
              "in-session close %u", code);
        CHECK(s_last_close_code == code, "in-session code %u", code);
    }
    {
        // The keepalive the event loop sends between handshakes and closes.
        esp_tls_t tls;
        CHECK(ws_send_ping(&tls), "ping");
        CHECK(tls.out.size() == 6 && tls.out[0] == 0x89 && tls.out[1] == 0x80, "ping frame");
    }
    {
        esp_tls_t tls;
        tls.in = server_frame(0x8, Bytes());
        uint8_t buf[16];
        s_last_close_code = 1234;
        CHECK(ws_recv_frame_nonblock(&tls, buf, sizeof(buf)) == NOISE_DEVICE_KEY_WS_RECV_CLOSED, "bare close");
        CHECK(s_last_close_code == 0, "a close without a code reports none");
    }
}

// A msg2 larger than the wire buffer (attestation evidence on a small no-PSRAM
// build): rejected at the frame header as an invalid handshake, which takes
// the slow device-auth backoff, not the network one; no allocation, no msg3.
static void test_oversized_msg2_through_firmware_websocket(const Case &c) {
    struct {
        size_t cap;
        size_t announced;
    } cases[] = {
        {7 * 1024, 10344 + 300},  // about 10 KB of evidence plus msg2 framing, Muse C6
        {16 * 1024, 16 * 1024 + 1},
    };
    for (const auto &k : cases) {
        NEW_RUN(run, backend, c);
        run.params.require_attestation = true;
        run.params.msg_buf_cap = k.cap;
        run.params.max_msg2_payload = k.cap - tn::InitiatorHandshake::kMinMessage2Size;
        esp_tls_t tls;
        tls.in = {0x82, 126, static_cast<uint8_t>(k.announced >> 8),
                  static_cast<uint8_t>(k.announced & 0xff)};
        tls.in.resize(tls.in.size() + k.announced, 0x5a);
        size_t allocs = g_allocs;
        noise_device_key_auth_result_t result = run_over_websocket(run, tls);
        CHECK(result == NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID, "cap %zu: got %s", k.cap,
              noise_device_key_auth_result_name(result));
        CHECK(strcmp(run.outcome.detail, "msg2_too_large") == 0, "cap %zu: detail %s", k.cap,
              run.outcome.detail);
        CHECK(tls.pos == 4, "cap %zu: read %zu bytes, past the frame header", k.cap, tls.pos);
        CHECK(g_allocs == allocs, "cap %zu: allocated for an oversized msg2", k.cap);
        std::vector<Bytes> headers;
        CHECK(client_frames(tls.out, &headers).size() == 1, "cap %zu: msg1 only", k.cap);
        CHECK(noise_device_key_auth_retry_delay_ms(result, 1) >= 30000,
              "cap %zu: must not retry on the network backoff", k.cap);
    }
}

int main() {
    test_inplace_websocket_sender();
    test_pong_replies_are_masked();
    test_known_answer_vectors();
    test_result_helpers();
    test_time_helpers();
    test_time_floor();
    std::vector<Case> cases = load_cases();
    for (const Case &c : cases) {
        test_responder_reproduces_transcript(c);
        test_replay(c, false);
        test_replay(c, true);
        test_replay_through_firmware_websocket(c);
    }
    const Case &c = cases[0];
    test_msg2_negatives(c);
    test_msg2_negatives(cases[1]);
    test_attestation_failures(c);
    test_local_attestation_failures(c);
    test_handshake_deadline(c);
    test_close_codes_and_io(c);
    test_close_frames_through_firmware_websocket(c);
    test_oversized_msg2_through_firmware_websocket(c);
    test_limits(c);
    printf("device handshake harness: all checks passed\n");
    return 0;
}
