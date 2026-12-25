/*
 * test_dlpack_safety.cpp -- Regression tests for DLPack tensor ownership safety:
 *   1. Zero buffer aliasing when holding multiple live DLManagedTensors at once
 *      (both inject_test_frame() and live UDP socket -> hml_reasm path).
 *   2. Zero use-after-free when reading a live DLManagedTensor AFTER
 *      HmlReceiverEngine::shutdown() and engine destruction (checked under ASan).
 *   3. Steady-state buffer pool recycling with zero leaks (checked under LSan).
 */

#include "hml_receiver_op.hpp"

#include <hml/hml_crc.h>
#include <hml/hml_protocol.h>
#include <hml/hml_sock.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

static_assert(!std::is_copy_constructible_v<hml::holoscan_bridge::HmlReceiverEngine>,
              "HmlReceiverEngine must not be copy-constructible");
static_assert(!std::is_copy_assignable_v<hml::holoscan_bridge::HmlReceiverEngine>,
              "HmlReceiverEngine must not be copy-assignable");

using hml::dlpack::DLManagedTensor;
using hml::dlpack::kDLCPU;
using hml::holoscan_bridge::HmlReceiverEngine;
using hml::holoscan_bridge::MemoryTier;
using hml::holoscan_bridge::ReceiverConfig;
using hml::holoscan_bridge::TransportKind;

static int g_fails = 0;

#define CHECK(cond, msg)                                                 \
  do {                                                                   \
    if (!(cond)) {                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
      g_fails++;                                                         \
    }                                                                    \
  } while (0)

static bool send_udp_frame(hml_sock_t *tx, uint32_t seq, const uint8_t *payload, size_t len) {
  uint8_t dg[HML_MAX_FRAG_SIZE];
  hml_frame_hdr h;
  std::memset(&h, 0, sizeof(h));
  h.stream_id = 1u;
  h.seq = seq;
  h.frag_idx = 0u;
  h.frag_cnt = 1u;
  h.flags = static_cast<uint8_t>(HML_FLAG_START | HML_FLAG_END);
  h.payload_len = static_cast<uint16_t>(len);
  hml_proto_frame_fill(&h, dg);
  std::memcpy(dg + HML_OFF_PAYLOAD, payload, len);
  hml_put_be16(dg + HML_OFF_PAYLOAD + len, hml_crc16(payload, len));
  return hml_sock_send(tx, dg, HML_FRAME_HDR_SIZE + len + HML_TRAIL_CRC_SIZE) == HML_OK;
}

static bool all_bytes_equal(const DLManagedTensor *t, size_t expected_len, uint8_t val) {
  if (!t || !t->dl_tensor.data || !t->dl_tensor.shape) return false;
  if (static_cast<size_t>(t->dl_tensor.shape[0]) != expected_len) return false;
  const auto *p = static_cast<const uint8_t *>(t->dl_tensor.data);
  for (size_t i = 0; i < expected_len; ++i) {
    if (p[i] != val) return false;
  }
  return true;
}

int main() {
  /* ---- Test 1: Multiple live tensors via inject_test_frame + post-destroy read ---- */
  {
    ReceiverConfig cfg;
    cfg.transport = TransportKind::kUdp;
    cfg.tier = MemoryTier::kCpu;
    cfg.udp_port = 55291;
    cfg.max_frame_bytes = 4096;

    auto engine = std::make_unique<HmlReceiverEngine>(cfg);
    CHECK(engine->initialize(), "engine initialize (inject test)");

    const size_t nbytes = 512;
    std::vector<uint8_t> b0(nbytes, 0x11), b1(nbytes, 0x22), b2(nbytes, 0x33), b3(nbytes, 0x44);

    DLManagedTensor *t0 = engine->inject_test_frame(b0.data(), nbytes);
    DLManagedTensor *t1 = engine->inject_test_frame(b1.data(), nbytes);
    DLManagedTensor *t2 = engine->inject_test_frame(b2.data(), nbytes);
    DLManagedTensor *t3 = engine->inject_test_frame(b3.data(), nbytes);

    CHECK(t0 && t1 && t2 && t3, "all 4 tensors allocated");
    CHECK(t0->dl_tensor.data != t1->dl_tensor.data, "t0 and t1 must not alias");
    CHECK(t1->dl_tensor.data != t2->dl_tensor.data, "t1 and t2 must not alias");
    CHECK(t2->dl_tensor.data != t3->dl_tensor.data, "t2 and t3 must not alias");

    CHECK(all_bytes_equal(t0, nbytes, 0x11), "t0 intact while t1..t3 live");
    CHECK(all_bytes_equal(t1, nbytes, 0x22), "t1 intact while t2..t3 live");
    CHECK(all_bytes_equal(t2, nbytes, 0x33), "t2 intact while t3 live");
    CHECK(all_bytes_equal(t3, nbytes, 0x44), "t3 intact");

    /* Release two tensors before destroy, keep two alive ACROSS engine destruction */
    t0->deleter(t0);
    t2->deleter(t2);
    engine->shutdown();
    engine.reset(); /* engine and pool destroyed while t1 & t3 are still live! */

    /* Must remain readable without use-after-free under ASan */
    CHECK(all_bytes_equal(t1, nbytes, 0x22), "t1 readable after engine destroyed");
    CHECK(all_bytes_equal(t3, nbytes, 0x44), "t3 readable after engine destroyed");

    t1->deleter(t1);
    t3->deleter(t3);
  }

  /* ---- Test 2: Live UDP socket -> hml_reasm -> multiple held tensors + post-close read ---- */
  {
    const uint16_t port = 55292;
    ReceiverConfig cfg;
    cfg.transport = TransportKind::kUdp;
    cfg.tier = MemoryTier::kCpu;
    cfg.udp_port = port;
    cfg.max_frame_bytes = 4096;

    auto engine = std::make_unique<HmlReceiverEngine>(cfg);
    CHECK(engine->initialize(), "engine initialize (live UDP test)");

    hml_sock_t *tx = nullptr;
    CHECK(hml_sock_udp_create(&tx, 0, 0, false) == HML_OK, "tx udp create");
    CHECK(hml_sock_set_dest(tx, 0x7F000001u, port) == HML_OK, "tx set dest");

    const size_t nbytes = 256;
    std::vector<uint8_t> p1(nbytes, 0xAA), p2(nbytes, 0xBB), p3(nbytes, 0xCC);
    CHECK(send_udp_frame(tx, 1, p1.data(), nbytes), "send udp frame 1");
    DLManagedTensor *u1 = engine->poll_frame(1000);
    CHECK(send_udp_frame(tx, 2, p2.data(), nbytes), "send udp frame 2");
    DLManagedTensor *u2 = engine->poll_frame(1000);
    CHECK(send_udp_frame(tx, 3, p3.data(), nbytes), "send udp frame 3");
    DLManagedTensor *u3 = engine->poll_frame(1000);

    CHECK(u1 && u2 && u3, "all 3 live UDP tensors received");
    CHECK(u1->dl_tensor.data != u2->dl_tensor.data, "u1 and u2 must not alias");
    CHECK(u2->dl_tensor.data != u3->dl_tensor.data, "u2 and u3 must not alias");
    CHECK(all_bytes_equal(u1, nbytes, 0xAA), "u1 intact after u2/u3 polled");
    CHECK(all_bytes_equal(u2, nbytes, 0xBB), "u2 intact after u3 polled");
    CHECK(all_bytes_equal(u3, nbytes, 0xCC), "u3 intact");

    hml_sock_close(tx);
    engine.reset(); /* destroy receiver while u1..u3 are still live */

    CHECK(all_bytes_equal(u1, nbytes, 0xAA), "u1 valid after receiver destroyed");
    CHECK(all_bytes_equal(u2, nbytes, 0xBB), "u2 valid after receiver destroyed");
    CHECK(all_bytes_equal(u3, nbytes, 0xCC), "u3 valid after receiver destroyed");

    u1->deleter(u1);
    u2->deleter(u2);
    u3->deleter(u3);
  }

  /* ---- Test 2b: Corrupted UDP datagrams must increment engine stats().errors ---- */
  {
    const uint16_t port = 55294;
    ReceiverConfig cfg;
    cfg.transport = TransportKind::kUdp;
    cfg.tier = MemoryTier::kCpu;
    cfg.udp_port = port;
    cfg.max_frame_bytes = 4096;

    HmlReceiverEngine engine(cfg);
    CHECK(engine.initialize(), "engine initialize (corrupt CRC error accounting)");

    hml_sock_t *tx = nullptr;
    CHECK(hml_sock_udp_create(&tx, 0, 0, false) == HML_OK, "tx udp create");
    CHECK(hml_sock_set_dest(tx, 0x7F000001u, port) == HML_OK, "tx set dest");

    uint8_t bad[32];
    std::memset(bad, 0xFF, sizeof(bad));
    CHECK(hml_sock_send(tx, bad, sizeof(bad)) == HML_OK, "send garbage datagram");
    DLManagedTensor *t = engine.poll_frame(50);
    CHECK(t == nullptr, "garbage datagram must not produce a tensor");
    CHECK(engine.stats().errors >= 1u, "garbage datagram must increment stats().errors");
    hml_sock_close(tx);
  }

  /* ---- Test 3: Steady-state pool reuse (100 cycles, zero leaks under LSan) ---- */
  {
    ReceiverConfig cfg;
    cfg.transport = TransportKind::kUdp;
    cfg.tier = MemoryTier::kCpu;
    cfg.udp_port = 55293;
    cfg.max_frame_bytes = 2048;

    HmlReceiverEngine engine(cfg);
    CHECK(engine.initialize(), "engine initialize (pool recycle test)");
    std::vector<uint8_t> buf(128);
    void *first_ptr = nullptr;
    int reused = 0;
    for (int i = 0; i < 100; ++i) {
      std::fill(buf.begin(), buf.end(), static_cast<uint8_t>(i & 0xFF));
      DLManagedTensor *t = engine.inject_test_frame(buf.data(), buf.size());
      CHECK(t != nullptr, "pool cycle tensor non-null");
      if (i == 0) first_ptr = t->dl_tensor.data;
      else if (t->dl_tensor.data == first_ptr) reused++;
      CHECK(all_bytes_equal(t, buf.size(), static_cast<uint8_t>(i & 0xFF)), "pool cycle bytes");
      t->deleter(t);
    }
    CHECK(reused >= 90, "pool recycled buffer blocks in steady state");
  }

  /* ---- Test 4: Verbs QP connect (INIT -> RTS) & partial-init cleanup ---- */
  {
    ReceiverConfig cfg;
    cfg.transport = TransportKind::kVerbs;
    cfg.tier = MemoryTier::kCpu;
    cfg.force_emulation = true;
    cfg.max_frame_bytes = 4096;

    HmlReceiverEngine engine(cfg);
    CHECK(engine.initialize(), "verbs engine initialize");

    hml_verbs_info info;
    CHECK(engine.get_verbs_info(&info), "get_verbs_info before connect");
    CHECK(info.qp_state == HML_VERBS_QPS_INIT, "verbs QP starts in INIT");

    uint8_t peer_gid[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 10, 0, 0, 1};
    CHECK(engine.connect_verbs_qp(0x20002u, peer_gid, 0x1000u), "connect_verbs_qp succeeds");
    CHECK(engine.get_verbs_info(&info), "get_verbs_info after connect");
    CHECK(info.qp_state == HML_VERBS_QPS_RTS, "verbs QP transitions to RTS");

    std::vector<uint8_t> v1(256, 0x5Au), v2(256, 0xA5u);
    DLManagedTensor *vt1 = engine.inject_test_frame(v1.data(), v1.size());
    DLManagedTensor *vt2 = engine.inject_test_frame(v2.data(), v2.size());
    CHECK(vt1 && vt2 && vt1->dl_tensor.data != vt2->dl_tensor.data,
          "verbs tensors do not alias");
    CHECK(all_bytes_equal(vt1, v1.size(), 0x5Au), "vt1 intact after vt2");
    CHECK(all_bytes_equal(vt2, v2.size(), 0xA5u), "vt2 intact");
    vt1->deleter(vt1);
    vt2->deleter(vt2);
  }

  {
    /* Verify failed initialize() cleans up partially allocated host_buffer_ (LSan check). */
    ReceiverConfig cfg;
    cfg.transport = TransportKind::kVerbs;
    cfg.tier = MemoryTier::kCpu;
    cfg.allow_emulation = false;
    cfg.force_emulation = false;
    cfg.dev_name = "nonexistent_hca_999";
    cfg.max_frame_bytes = 4096;

    HmlReceiverEngine bad_engine(cfg);
    CHECK(!bad_engine.initialize(), "nonexistent verbs HCA without emulation must fail");
    /* Destructor calls shutdown() which must free host_buffer_ with zero leak. */
  }

  if (g_fails != 0) {
    std::fprintf(stderr, "test_dlpack_safety: %d failure(s)\n", g_fails);
    return 1;
  }
  std::printf("test_dlpack_safety: ALL CHECKS PASSED (zero aliasing, post-close safe, pool recycled)\n");
  return 0;
}
