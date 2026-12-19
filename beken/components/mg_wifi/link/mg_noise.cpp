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

/* The C face of noise_core's ClientSession (mg_noise.h). */
#include <new>
#include <string.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/gcm.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/ServiceCodec.h>

#include "mg_noise.h"

/* noise_core's src/X25519Hacl.c: out = X25519(scalar, u), the scalar clamped and u's top bit masked (RFC 7748). */
extern "C" void noise_core_x25519_hacl(uint8_t out[32], const uint8_t scalar[32], const uint8_t u[32]);

using namespace musegadgets::noise::core;

namespace {

constexpr uint8_t kBasePoint[32] = {9};

bool Valid(ConstByteSpan b) noexcept
{
	return b.data() != nullptr || b.empty();
}

bool Exact(ConstByteSpan b, size_t n) noexcept
{
	return b.size() == n && b.data() != nullptr;
}

bool Exact(ByteSpan b, size_t n) noexcept
{
	return b.size() == n && b.data() != nullptr;
}

void Wipe(void *p, size_t n) noexcept
{
	if (p && n) {
		mbedtls_platform_zeroize(p, n);
	}
}

bool AllZero(const uint8_t *p, size_t n) noexcept
{
	uint8_t any = 0;
	for (size_t i = 0; i < n; i++) {
		any |= p[i];
	}
	return any == 0;
}

/*
 * The session's crypto. The SDK's mbedTLS profile has neither PSA Crypto nor Curve25519, so this is a backend of its
 * own on mbedTLS's classic API (the TrustEngine accelerates AES and SHA-256 on the board), with X25519 from HACL*.
 * Each session has its own CTR-DRBG, seeded from the caller's entropy source (the board's TRNG), else mbedTLS's
 * own; no lock is needed: a session is used from one task.
 */
class Backend final : public CryptoBackend {
 public:
	explicit Backend(int (*random)(uint8_t *, size_t) = nullptr) noexcept : random_(random)
	{
		mbedtls_entropy_init(&entropy_);
		mbedtls_ctr_drbg_init(&drbg_);
	}

	~Backend() noexcept override
	{
		mbedtls_ctr_drbg_free(&drbg_);
		mbedtls_entropy_free(&entropy_);
	}

	Backend(const Backend &) = delete;
	Backend &operator=(const Backend &) = delete;

	Status Random(ByteSpan out) noexcept override
	{
		if (!Valid(ConstByteSpan(out.data(), out.size()))) {
			return Status::InvalidArgument();
		}
		if (!seeded_) {
			static const unsigned char pers[] = "mg.noise";
			int rc = random_ ? mbedtls_ctr_drbg_seed(&drbg_, Entropy, this, pers, sizeof(pers) - 1)
					 : mbedtls_ctr_drbg_seed(&drbg_, mbedtls_entropy_func, &entropy_, pers, sizeof(pers) - 1);
			if (rc != 0) {
				return Status::Unavailable();
			}
			seeded_ = true;
		}
		for (size_t off = 0; off < out.size();) {
			size_t k = out.size() - off;
			if (k > MBEDTLS_CTR_DRBG_MAX_REQUEST) {
				k = MBEDTLS_CTR_DRBG_MAX_REQUEST;
			}
			if (mbedtls_ctr_drbg_random(&drbg_, out.data() + off, k) != 0) {
				return Status::Internal();
			}
			off += k;
		}
		return OkStatus();
	}

	Status X25519GenerateKeypair(ByteSpan priv, ByteSpan pub) noexcept override
	{
		if (!Exact(priv, kX25519KeySize) || !Exact(pub, kX25519KeySize)) {
			return Status::InvalidArgument();
		}
		Status s = Random(priv);
		if (!s.ok()) {
			return s;
		}
		noise_core_x25519_hacl(pub.data(), priv.data(), kBasePoint);
		return OkStatus();
	}

	Status X25519PublicFromPrivate(ConstByteSpan priv, ByteSpan pub) noexcept override
	{
		if (!Exact(priv, kX25519KeySize) || !Exact(pub, kX25519KeySize)) {
			return Status::InvalidArgument();
		}
		noise_core_x25519_hacl(pub.data(), priv.data(), kBasePoint);
		return OkStatus();
	}

	Status X25519Dh(ConstByteSpan priv, ConstByteSpan peer, ByteSpan shared) noexcept override
	{
		if (!Exact(priv, kX25519KeySize) || !Exact(peer, kX25519KeySize) || !Exact(shared, kX25519KeySize)) {
			return Status::InvalidArgument();
		}
		uint8_t out[32];
		noise_core_x25519_hacl(out, priv.data(), peer.data());
		Status s = OkStatus();
		if (AllZero(out, sizeof(out))) {
			s = Status::InvalidArgument();   /* a small-order peer key */
		} else {
			memcpy(shared.data(), out, sizeof(out));
		}
		Wipe(out, sizeof(out));
		return s;
	}

	Status Sha256(ConstByteSpan data, ByteSpan digest) noexcept override
	{
		return Sha256Concat(data, ConstByteSpan(), digest);
	}

	Status Sha256Concat(ConstByteSpan prefix, ConstByteSpan suffix, ByteSpan digest) noexcept override
	{
		if (!Valid(prefix) || !Valid(suffix) || !Exact(digest, kSha256DigestSize)) {
			return Status::InvalidArgument();
		}
		ConstByteSpan parts[2] = {prefix, suffix};
		return Md(nullptr, 0, Span<const ConstByteSpan>(parts, 2), digest);
	}

	Status HmacSha256(ConstByteSpan key, Span<const ConstByteSpan> inputs, ByteSpan digest) noexcept override
	{
		if (!Valid(key) || key.empty() || (inputs.data() == nullptr && !inputs.empty()) ||
		    !Exact(digest, kSha256DigestSize)) {
			return Status::InvalidArgument();
		}
		for (size_t i = 0; i < inputs.size(); i++) {
			if (!Valid(inputs[i])) {
				return Status::InvalidArgument();
			}
		}
		return Md(key.data(), key.size(), inputs, digest);
	}

	Status HkdfSha256(ConstByteSpan salt, ConstByteSpan ikm, ConstByteSpan info, Span<ByteSpan> outputs) noexcept override
	{
		if (!Valid(salt) || !Valid(ikm) || !Valid(info) || outputs.data() == nullptr || outputs.empty() ||
		    outputs.size() > kMaxHkdfSha256Outputs) {
			return Status::InvalidArgument();
		}
		for (size_t i = 0; i < outputs.size(); i++) {
			if (!Exact(outputs[i], kSha256DigestSize)) {
				return Status::InvalidArgument();
			}
		}
		const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
		uint8_t okm[kSha256DigestSize * kMaxHkdfSha256Outputs];
		size_t n = outputs.size() * kSha256DigestSize;
		if (!md || mbedtls_hkdf(md, salt.empty() ? nullptr : salt.data(), salt.size(), ikm.empty() ? nullptr : ikm.data(),
					ikm.size(), info.empty() ? nullptr : info.data(), info.size(), okm, n) != 0) {
			Wipe(okm, sizeof(okm));
			return Status::Internal();
		}
		for (size_t i = 0; i < outputs.size(); i++) {
			memcpy(outputs[i].data(), okm + i * kSha256DigestSize, kSha256DigestSize);
		}
		Wipe(okm, sizeof(okm));
		return OkStatus();
	}

	/* In place (out == plaintext) is how the transport seals. */
	Status Aes256GcmSeal(ConstByteSpan key, ConstByteSpan nonce, ConstByteSpan aad, ConstByteSpan plaintext,
			     ByteSpan out) noexcept override
	{
		if (!Exact(key, kAes256GcmKeySize) || !Exact(nonce, kAes256GcmNonceSize) || !Valid(aad) || !Valid(plaintext) ||
		    out.data() == nullptr || out.size() != plaintext.size() + kAes256GcmTagSize) {
			return Status::InvalidArgument();
		}
		mbedtls_gcm_context ctx;
		mbedtls_gcm_init(&ctx);
		bool ok = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key.data(), 256) == 0 &&
			  mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_ENCRYPT, plaintext.size(), nonce.data(), nonce.size(),
						    aad.empty() ? nullptr : aad.data(), aad.size(),
						    plaintext.empty() ? nullptr : plaintext.data(), out.data(), kAes256GcmTagSize,
						    out.data() + plaintext.size()) == 0;
		mbedtls_gcm_free(&ctx);
		if (!ok) {
			Wipe(out.data(), out.size());
			return Status::Internal();
		}
		return OkStatus();
	}

	Status Aes256GcmOpen(ConstByteSpan key, ConstByteSpan nonce, ConstByteSpan aad, ConstByteSpan in,
			     ByteSpan plaintext) noexcept override
	{
		if (!Exact(key, kAes256GcmKeySize) || !Exact(nonce, kAes256GcmNonceSize) || !Valid(aad) || !Valid(in) ||
		    in.size() < kAes256GcmTagSize) {
			return Status::InvalidArgument();
		}
		size_t n = in.size() - kAes256GcmTagSize;
		if (plaintext.size() != n || (plaintext.data() == nullptr && n)) {
			return Status::InvalidArgument();
		}
		mbedtls_gcm_context ctx;
		mbedtls_gcm_init(&ctx);
		int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key.data(), 256);
		if (rc == 0) {
			rc = mbedtls_gcm_auth_decrypt(&ctx, n, nonce.data(), nonce.size(), aad.empty() ? nullptr : aad.data(),
						      aad.size(), in.data() + n, kAes256GcmTagSize, n ? in.data() : nullptr,
						      n ? plaintext.data() : nullptr);
		}
		mbedtls_gcm_free(&ctx);
		if (rc != 0) {
			Wipe(plaintext.data(), plaintext.size());
			return rc == MBEDTLS_ERR_GCM_AUTH_FAILED ? Status::Unauthenticated() : Status::Internal();
		}
		return OkStatus();
	}

 private:
	static int Entropy(void *ctx, unsigned char *out, size_t n) noexcept
	{
		Backend *b = static_cast<Backend *>(ctx);
		return b->random_(out, n) == 0 ? 0 : MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED;
	}

	/* SHA-256 over the parts, or HMAC-SHA256 under key when there is one. */
	static Status Md(const uint8_t *key, size_t key_len, Span<const ConstByteSpan> parts, ByteSpan digest) noexcept
	{
		const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
		if (!md) {
			return Status::Internal();
		}
		mbedtls_md_context_t ctx;
		mbedtls_md_init(&ctx);
		bool hmac = key != nullptr;
		bool ok = mbedtls_md_setup(&ctx, md, hmac ? 1 : 0) == 0 &&
			  (hmac ? mbedtls_md_hmac_starts(&ctx, key, key_len) : mbedtls_md_starts(&ctx)) == 0;
		for (size_t i = 0; ok && i < parts.size(); i++) {
			if (!parts[i].empty()) {
				ok = (hmac ? mbedtls_md_hmac_update(&ctx, parts[i].data(), parts[i].size())
					   : mbedtls_md_update(&ctx, parts[i].data(), parts[i].size())) == 0;
			}
		}
		ok = ok && (hmac ? mbedtls_md_hmac_finish(&ctx, digest.data()) : mbedtls_md_finish(&ctx, digest.data())) == 0;
		mbedtls_md_free(&ctx);
		if (!ok) {
			Wipe(digest.data(), digest.size());
			return Status::Internal();
		}
		return OkStatus();
	}

	int (*random_)(uint8_t *, size_t);
	mbedtls_entropy_context entropy_;
	mbedtls_ctr_drbg_context drbg_;
	bool seeded_ = false;
};

constexpr size_t kPeerExtra = 512;   /* the VM's message 2 payload */
constexpr size_t kHeaders = 32;      /* headers one frame may carry */
constexpr size_t kFrameMax = MGN_IN_MAX + 64;

ServiceType Service(int service) noexcept
{
	return service == MGN_SERVICE_GADGET ? ServiceType::Gadget : ServiceType::Daemon;
}

} // namespace

struct mgn {
	void (*release)(void *);
	Backend crypto;
	ClientSession session;
	Status last;
	DecodedServiceFrame in;           /* the frame the last mgn_in() completed: views into tf or msg */
	bool have_in;
	HeaderView in_hdrs[kHeaders];
	HeaderView out_hdrs[kHeaders];
	uint8_t env_out[MGN_RAW_MAX];     /* the outbound envelope (live until mgn_has_out() is false) */
	uint8_t frame[kFrameMax];         /* a service frame being encoded, either way */
	uint8_t tf[kFrameMax];            /* one decrypted transport frame */
	uint8_t msg[MGN_IN_MAX];          /* an inbound message reassembled from several transport frames */
	uint8_t env_in[kFrameMax];        /* the last inbound frame as an envelope */
	uint8_t extra[kPeerExtra];

	explicit mgn(int (*random)(uint8_t *, size_t)) noexcept
		: release(nullptr), crypto(random), session(crypto), last(OkStatus()), in(), have_in(false)
	{
	}
};

extern "C" {

mgn_t *mgn_new(void *(*alloc)(size_t), void (*release)(void *), int (*random)(uint8_t *, size_t))
{
	void *mem = alloc ? alloc(sizeof(mgn)) : nullptr;
	if (!mem) {
		return nullptr;
	}
	mgn *n = new (mem) mgn(random);
	n->release = release;
	return n;
}

void mgn_free(mgn_t *n)
{
	if (!n) {
		return;
	}
	void (*release)(void *) = n->release;
	n->~mgn();
	Wipe(static_cast<void *>(n), sizeof(*n));   /* the scratch held plaintext */
	if (release) {
		release(n);
	}
}

static int fail(mgn_t *n, Status s)
{
	n->last = s;
	return -1;
}

int mgn_msg1(mgn_t *n, uint8_t *out, size_t cap)
{
	StatusWithSize r = n->session.WriteHandshakeMessage1(ByteSpan(out, cap));
	return r.ok() ? static_cast<int>(r.size()) : fail(n, r.status());
}

int mgn_msg2(mgn_t *n, const uint8_t *in, size_t len)
{
	size_t written = 0;
	Status s = n->session.ReadHandshakeMessage2(ConstByteSpan(in, len), ByteSpan(n->extra, sizeof(n->extra)), written);
	Wipe(n->extra, sizeof(n->extra));
	return s.ok() ? 0 : fail(n, s);
}

int mgn_msg3(mgn_t *n, uint8_t *out, size_t cap)
{
	/* The bearer token rides the upgrade's Authorization header: message 3's payload is empty. */
	StatusWithSize r = n->session.WriteHandshakeMessage3(ConstByteSpan(), ByteSpan(out, cap));
	if (!r.ok()) {
		return fail(n, r.status());
	}
	return n->session.isEstablished() ? static_cast<int>(r.size()) : fail(n, Status::Internal());
}

bool mgn_established(const mgn_t *n)
{
	return n->session.isEstablished();
}

static int started(mgn_t *n, StatusWithSize r)
{
	Wipe(n->frame, sizeof(n->frame));
	return r.ok() ? 0 : fail(n, r.status());
}

int mgn_raw_out(mgn_t *n, const uint8_t *msg, size_t len)
{
	ConstByteSpan bytes(msg, len);
	DecodedServiceRequestEnvelope env;
	DecodedServiceFrame f;
	if (!ValidateClientEnvelopeDetailed(bytes).ok() || !DecodeServiceRequestEnvelopeDetailed(bytes, env).ok() ||
	    !DecodeServiceFrameDetailed(env.payload, Span<HeaderView>(n->out_hdrs, kHeaders), f).ok()) {
		return fail(n, Status::InvalidArgument());
	}
	ByteSpan fs(n->frame, sizeof(n->frame)), es(n->env_out, sizeof(n->env_out));
	switch (f.kind) {
	case ServiceFrameKind::Request:
		return started(n, n->session.StartOutboundApplicationRequest(env.service, f.stream_id, f.request, fs, es));
	case ServiceFrameKind::BodyChunk:
		return started(n, n->session.StartOutboundBodyChunk(env.service, f.stream_id, f.body_chunk, fs, es));
	case ServiceFrameKind::Reset:
		return started(n, n->session.StartOutboundReset(env.service, f.stream_id, f.reset, fs, es));
	default:
		return fail(n, Status::InvalidArgument());
	}
}

int mgn_request_out(mgn_t *n, int service, int64_t stream, const char *verb, const char *path)
{
	ApplicationRequestView req;
	req.verb = StringView(verb);
	req.path = StringView(path);
	req.end_body = false;
	return started(n, n->session.StartOutboundApplicationRequest(Service(service), stream, req,
								      ByteSpan(n->frame, sizeof(n->frame)),
								      ByteSpan(n->env_out, sizeof(n->env_out))));
}

int mgn_body_out(mgn_t *n, int service, int64_t stream, const uint8_t *data, size_t len, bool end_body)
{
	BodyChunkView chunk;
	chunk.data = ConstByteSpan(data, len);
	chunk.end_body = end_body;
	return started(n, n->session.StartOutboundBodyChunk(Service(service), stream, chunk,
							     ByteSpan(n->frame, sizeof(n->frame)),
							     ByteSpan(n->env_out, sizeof(n->env_out))));
}

int mgn_reset_out(mgn_t *n, int service, int64_t stream, const char *reason)
{
	ResetView reset;
	reset.code = ResetCode::Cancelled;
	reset.reason = StringView(reason ? reason : "");
	return started(n, n->session.StartOutboundReset(Service(service), stream, reset, ByteSpan(n->frame, sizeof(n->frame)),
							 ByteSpan(n->env_out, sizeof(n->env_out))));
}

bool mgn_has_out(const mgn_t *n)
{
	return n->session.HasOutboundWebSocketPayload();
}

int mgn_out(mgn_t *n, uint8_t *out, size_t cap)
{
	StatusWithSize r = n->session.WriteNextOutboundWebSocketPayload(ByteSpan(out, cap));
	return r.ok() ? static_cast<int>(r.size()) : fail(n, r.status());
}

int mgn_in(mgn_t *n, const uint8_t *ws, size_t len, mgn_info_t *fi)
{
	memset(fi, 0, sizeof(*fi));
	n->have_in = false;
	ClientSessionInboundResult r = n->session.ProcessInboundWebSocketPayload(
		ConstByteSpan(ws, len), ByteSpan(n->tf, sizeof(n->tf)), ByteSpan(n->msg, sizeof(n->msg)),
		Span<HeaderView>(n->in_hdrs, kHeaders));
	if (r.frame_status == InboundFrameStatus::Violation) {
		return fail(n, r.status.ok() ? Status::DataLoss() : r.status);
	}
	if (r.frame_status != InboundFrameStatus::Complete) {
		/* NeedMore: OK is more to come; anything else (a frame over our buffers) can't go on */
		return r.status.ok() ? 0 : fail(n, r.status);
	}
	const DecodedServiceFrame &f = r.frame;
	n->in = f;
	n->have_in = true;
	fi->stream = f.stream_id;
	switch (f.kind) {
	case ServiceFrameKind::Response:
		fi->kind = MGN_F_RESPONSE;
		fi->status = f.response.status;
		fi->data = f.response.body.data();
		fi->len = f.response.body.size();
		fi->end_body = f.response.end_body;
		break;
	case ServiceFrameKind::BodyChunk:
		fi->kind = MGN_F_BODY;
		fi->data = f.body_chunk.data.data();
		fi->len = f.body_chunk.data.size();
		fi->end_body = f.body_chunk.end_body;
		break;
	case ServiceFrameKind::Reset:
		fi->kind = MGN_F_RESET;
		break;
	default:
		fi->kind = MGN_F_OTHER;
		break;
	}
	return 1;
}

int mgn_in_envelope(mgn_t *n, const uint8_t **msg, size_t *len)
{
	*msg = nullptr;
	*len = 0;
	if (!n->have_in) {
		return fail(n, Status::FailedPrecondition());
	}
	StatusWithSize f = EncodeServiceFrame(n->in, ByteSpan(n->frame, sizeof(n->frame)));
	if (!f.ok()) {
		return fail(n, f.status());
	}
	StatusWithSize e = EncodeServiceResponseEnvelope(ConstByteSpan(n->frame, f.size()), ByteSpan(n->env_in, sizeof(n->env_in)));
	Wipe(n->frame, f.size());
	if (!e.ok()) {
		return fail(n, e.status());
	}
	*msg = n->env_in;
	*len = e.size();
	return 0;
}

int mgn_x25519_selftest(void)
{
	/* RFC 7748 section 6.1 */
	static const uint8_t a_priv[32] = {0x77, 0x07, 0x6d, 0x0a, 0x73, 0x18, 0xa5, 0x7d, 0x3c, 0x16, 0xc1,
					   0x72, 0x51, 0xb2, 0x66, 0x45, 0xdf, 0x4c, 0x2f, 0x87, 0xeb, 0xc0,
					   0x99, 0x2a, 0xb1, 0x77, 0xfb, 0xa5, 0x1d, 0xb9, 0x2c, 0x2a};
	static const uint8_t a_pub[32] = {0x85, 0x20, 0xf0, 0x09, 0x89, 0x30, 0xa7, 0x54, 0x74, 0x8b, 0x7d,
					  0xdc, 0xb4, 0x3e, 0xf7, 0x5a, 0x0d, 0xbf, 0x3a, 0x0d, 0x26, 0x38,
					  0x1a, 0xf4, 0xeb, 0xa4, 0xa9, 0x8e, 0xaa, 0x9b, 0x4e, 0x6a};
	static const uint8_t b_pub[32] = {0xde, 0x9e, 0xdb, 0x7d, 0x7b, 0x7d, 0xc1, 0xb4, 0xd3, 0x5b, 0x61,
					  0xc2, 0xec, 0xe4, 0x35, 0x37, 0x3f, 0x83, 0x43, 0xc8, 0x5b, 0x78,
					  0x67, 0x4d, 0xad, 0xfc, 0x7e, 0x14, 0x6f, 0x88, 0x2b, 0x4f};
	static const uint8_t k[32] = {0x4a, 0x5d, 0x9d, 0x5b, 0xa4, 0xce, 0x2d, 0xe1, 0x72, 0x8e, 0x3b,
				      0xf4, 0x80, 0x35, 0x0f, 0x25, 0xe0, 0x7e, 0x21, 0xc9, 0x47, 0xd1,
				      0x9e, 0x33, 0x76, 0xf0, 0x9b, 0x3c, 0x1e, 0x16, 0x17, 0x42};
	static const uint8_t zero[32] = {0};
	Backend c;
	uint8_t pub[32], sh[32];
	if (!c.X25519PublicFromPrivate(ConstByteSpan(a_priv, 32), ByteSpan(pub, 32)).ok() || memcmp(pub, a_pub, 32)) {
		return -1;
	}
	if (!c.X25519Dh(ConstByteSpan(a_priv, 32), ConstByteSpan(b_pub, 32), ByteSpan(sh, 32)).ok() || memcmp(sh, k, 32)) {
		return -2;
	}
	if (c.X25519Dh(ConstByteSpan(a_priv, 32), ConstByteSpan(zero, 32), ByteSpan(sh, 32)).ok()) {
		return -3;   /* the zero point must be refused */
	}
	return 0;
}

int mgn_gcm_selftest(uint8_t *buf)
{
	/* AES-256-GCM test case 14 (McGrew and Viega): K, IV, P all zero */
	static const uint8_t expect[32] = {0xce, 0xa7, 0x40, 0x3d, 0x4d, 0x60, 0x6b, 0x6e, 0x07, 0x4e, 0xc5,
					   0xd3, 0xba, 0xf3, 0x9d, 0x18, 0xd0, 0xd1, 0xc8, 0xa7, 0x99, 0x99,
					   0x6b, 0xf0, 0x26, 0x5b, 0x98, 0xb5, 0xd4, 0x8a, 0xb9, 0x19};
	static const uint8_t key[32] = {0}, nonce[12] = {0};
	Backend c;
	memset(buf, 0, 16);
	if (!c.Aes256GcmSeal(ConstByteSpan(key, 32), ConstByteSpan(nonce, 12), ConstByteSpan(), ConstByteSpan(buf, 16),
			     ByteSpan(buf + 16, 32))
		     .ok() ||
	    memcmp(buf + 16, expect, 32)) {
		return -1;
	}
	memset(buf + 48, 0xA5, 16);
	if (!c.Aes256GcmOpen(ConstByteSpan(key, 32), ConstByteSpan(nonce, 12), ConstByteSpan(), ConstByteSpan(buf + 16, 32),
			     ByteSpan(buf + 48, 16))
		     .ok() ||
	    memcmp(buf + 48, buf, 16)) {
		return -2;
	}
	return 0;
}

const char *mgn_last_error(const mgn_t *n)
{
	return n ? n->last.str() : "no session";
}

} // extern "C"

#if defined(MGN_HOST_TEST)
/* The host test checks this backend against the cacophony Noise_XX vector. */
CryptoBackend *mgn_test_backend_new(void)
{
	return new (std::nothrow) Backend();
}
#endif
