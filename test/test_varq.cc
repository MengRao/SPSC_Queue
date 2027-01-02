#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <thread>
#include <vector>

#include "../SPSCVarQueue.h"

namespace {

struct RefMsg
{
  uint16_t size;
  uint16_t msg_type;
  uint32_t userdata;
  std::vector<uint8_t> payload;
};

template<uint32_t Bytes>
struct RefQueue
{
  static constexpr uint32_t BLK_CNT = Bytes / 64;
  uint32_t write_idx = 0;
  uint32_t read_idx = 0;
  std::deque<RefMsg> fifo;
  std::deque<uint32_t> blk_counts;
  uint32_t pending_blk_sz = 0;
  uint16_t pending_total_sz = 0;

  bool alloc(uint16_t payload_sz) {
    uint16_t total_sz = static_cast<uint16_t>(payload_sz + 8);
    uint32_t blk_sz = (total_sz + 63u) / 64u;
    uint32_t padding_sz = BLK_CNT - (write_idx % BLK_CNT);
    bool rewind = blk_sz > padding_sz;
    uint32_t min_read_idx = write_idx + blk_sz + (rewind ? padding_sz : 0u) - BLK_CNT;
    if (static_cast<int32_t>(read_idx - min_read_idx) < 0) return false;
    if (rewind) write_idx += padding_sz;
    pending_blk_sz = blk_sz;
    pending_total_sz = total_sz;
    return true;
  }

  void push(uint16_t msg_type, uint32_t userdata, const std::vector<uint8_t>& payload) {
    fifo.push_back({pending_total_sz, msg_type, userdata, payload});
    blk_counts.push_back(pending_blk_sz);
    write_idx += pending_blk_sz;
  }

  void pop() {
    uint32_t blk_sz = blk_counts.front();
    uint32_t padding_sz = BLK_CNT - (read_idx % BLK_CNT);
    if (blk_sz > padding_sz) read_idx += padding_sz;
    read_idx += blk_sz;
    fifo.pop_front();
    blk_counts.pop_front();
  }
};

void test_layout_and_zero_init() {
  using Q = SPSCVarQueue<2048>;
  static_assert(sizeof(Q) == 2048 + 256, "SPSCVarQueue size must stay unchanged");

  // Shared-memory IPC maps zeroed pages without running the constructor.
  alignas(128) uint8_t raw[sizeof(Q)];
  std::memset(raw, 0, sizeof(raw));
  auto* q = reinterpret_cast<Q*>(raw);

  const uint16_t sizes[] = {0, 1, 7, 8, 55, 56, 57, 63, 64, 119, 120, 121, 184, 185, 504, 505};
  for (uint16_t sz : sizes) {
    auto* h = q->alloc(sz);
    assert(h != nullptr);
    assert(h->size == sz + sizeof(Q::MsgHeader));
    h->msg_type = sz;
    h->userdata = 0xA5000000u ^ sz;
    uint8_t* p = reinterpret_cast<uint8_t*>(h + 1);
    for (uint16_t i = 0; i < sz; ++i) p[i] = static_cast<uint8_t>((i * 13 + sz) & 0xFF);
    q->push();

    // Repeated front() without pop() must return the same message and keep pop() accurate.
    auto* f1 = q->front();
    auto* f2 = q->front();
    assert(f1 != nullptr && f1 == f2);
    assert(f1->size == sz + sizeof(Q::MsgHeader));
    assert(f1->msg_type == sz);
    assert(f1->userdata == (0xA5000000u ^ sz));
    const uint8_t* rp = reinterpret_cast<const uint8_t*>(f1 + 1);
    for (uint16_t i = 0; i < sz; ++i) assert(rp[i] == static_cast<uint8_t>((i * 13 + sz) & 0xFF));
    q->pop();
    assert(q->front() == nullptr);
  }

  // Exact full-ring message succeeds from block 0; oversized returns nullptr.
  alignas(128) uint8_t raw2[sizeof(Q)];
  std::memset(raw2, 0, sizeof(raw2));
  auto* q2 = reinterpret_cast<Q*>(raw2);
  auto* hf = q2->alloc(2040);
  assert(hf != nullptr && hf->size == 2048);
  hf->userdata = 0xDEADBEEFu;
  q2->push();
  auto* ff = q2->front();
  assert(ff != nullptr && ff->size == 2048 && ff->userdata == 0xDEADBEEFu);
  q2->pop();
  assert(q2->front() == nullptr);
  assert(q2->alloc(2041) == nullptr);
}

void test_rewind_and_aborted_alloc() {
  using Q = SPSCVarQueue<512>; // 8 blocks
  Q q;
  for (int i = 0; i < 6; ++i) {
    auto* h = q.alloc(16);
    assert(h != nullptr);
    h->userdata = static_cast<uint32_t>(i);
    q.push();
    auto* f = q.front();
    assert(f != nullptr && f->userdata == static_cast<uint32_t>(i));
    q.pop();
  }

  // Trigger rewind at slot 6 with a 3-block message, then inspect before push().
  auto* h = q.alloc(140);
  assert(h != nullptr);
  assert(q.front() == nullptr);

  // Abort that alloc() without push() and replace it with a 1-block message.
  auto* h2 = q.alloc(24);
  assert(h2 != nullptr && h2->size == 32);
  h2->userdata = 777;
  q.push();

  auto* f = q.front();
  assert(f != nullptr && f->size == 32 && f->userdata == 777);
  q.pop();
  assert(q.front() == nullptr);

  // Push a burst that crosses a rewind boundary and verify every message in order.
  for (int i = 0; i < 5; ++i) {
    auto* x = q.alloc(16);
    assert(x != nullptr);
    x->userdata = static_cast<uint32_t>(10 + i);
    q.push();
    auto* r = q.front();
    assert(r != nullptr && r->userdata == static_cast<uint32_t>(10 + i));
    q.pop();
  }
  // Now at slot 6 (2 blocks left): push 1-block at slot 6, then 2-block (rewinds slot 7 -> 0).
  auto* m1 = q.alloc(16);
  assert(m1 != nullptr);
  m1->userdata = 101;
  q.push();
  auto* m2 = q.alloc(80);
  assert(m2 != nullptr);
  m2->userdata = 102;
  q.push();

  auto* r1 = q.front();
  assert(r1 != nullptr && r1->userdata == 101 && r1->size == 24);
  q.pop();
  auto* r2 = q.front();
  assert(r2 != nullptr && r2->userdata == 102 && r2->size == 88);
  q.pop();
  assert(q.front() == nullptr);
}

void test_randomized_against_reference() {
  using Q = SPSCVarQueue<1024>; // 16 blocks
  alignas(128) uint8_t raw[sizeof(Q)];
  std::memset(raw, 0, sizeof(raw));
  auto* q = reinterpret_cast<Q*>(raw);
  RefQueue<1024> ref;

  uint32_t rng = 0xCAFEBABEu;
  for (uint32_t step = 0; step < 20000; ++step) {
    rng = rng * 1664525u + 1013904223u;
    uint32_t action = (rng >> 24) % 10;
    if (action < 6) {
      uint16_t sz;
      uint32_t bucket = (rng >> 16) & 7u;
      if (bucket == 0) sz = 0;
      else if (bucket == 1) sz = 56;
      else if (bucket == 2) sz = 57;
      else if (bucket == 3) sz = 120;
      else if (bucket == 4) sz = 121;
      else if (bucket == 5) sz = 200;
      else if (bucket == 6) sz = static_cast<uint16_t>((rng >> 4) % 400u);
      else sz = 1024;

      bool ref_ok = ref.alloc(sz);
      auto* h = q->alloc(sz);
      assert((h != nullptr) == ref_ok);
      if (ref_ok) {
        assert(h->size == sz + sizeof(Q::MsgHeader));
        h->msg_type = static_cast<uint16_t>(step & 0xFFFFu);
        h->userdata = step;
        std::vector<uint8_t> payload(sz);
        for (uint16_t i = 0; i < sz; ++i) payload[i] = static_cast<uint8_t>((step * 31 + i) & 0xFF);
        if (sz > 0) std::memcpy(h + 1, payload.data(), sz);
        q->push();
        ref.push(static_cast<uint16_t>(step & 0xFFFFu), step, payload);
      }
    }
    else {
      auto* f = q->front();
      if (ref.fifo.empty()) {
        assert(f == nullptr);
      }
      else {
        assert(f != nullptr);
        const auto& rf = ref.fifo.front();
        assert(f->size == rf.size);
        assert(f->msg_type == rf.msg_type);
        assert(f->userdata == rf.userdata);
        if (!rf.payload.empty()) {
          assert(std::memcmp(f + 1, rf.payload.data(), rf.payload.size()) == 0);
        }
        q->pop();
        ref.pop();
      }
    }
  }
  while (!ref.fifo.empty()) {
    auto* f = q->front();
    assert(f != nullptr && f->size == ref.fifo.front().size && f->userdata == ref.fifo.front().userdata);
    q->pop();
    ref.pop();
  }
  assert(q->front() == nullptr);
}

void test_multithreaded() {
  using Q = SPSCVarQueue<8192>;
  static Q q;
  constexpr uint32_t kMsgs = 500000;

  std::thread prod([&]() {
    for (uint32_t i = 0; i < kMsgs; ++i) {
      uint16_t nlong = static_cast<uint16_t>((i % 25) + 1);
      uint16_t payload_sz = static_cast<uint16_t>(nlong * sizeof(uint64_t));
      Q::MsgHeader* h = nullptr;
      while ((h = q.alloc(payload_sz)) == nullptr) {
      }
      h->msg_type = nlong;
      h->userdata = i;
      uint64_t* v = reinterpret_cast<uint64_t*>(h + 1);
      for (uint16_t k = 0; k < nlong; ++k) {
        v[k] = (static_cast<uint64_t>(i) << 16) ^ k ^ 0x5A5A5A5A5A5A5A5AULL;
      }
      q.push();
    }
  });

  std::thread cons([&]() {
    for (uint32_t i = 0; i < kMsgs; ++i) {
      Q::MsgHeader* h = nullptr;
      while ((h = q.front()) == nullptr) {
      }
      uint16_t nlong = static_cast<uint16_t>((i % 25) + 1);
      assert(h->size == nlong * sizeof(uint64_t) + sizeof(Q::MsgHeader));
      assert(h->msg_type == nlong);
      assert(h->userdata == i);
      const uint64_t* v = reinterpret_cast<const uint64_t*>(h + 1);
      for (uint16_t k = 0; k < nlong; ++k) {
        assert(v[k] == ((static_cast<uint64_t>(i) << 16) ^ k ^ 0x5A5A5A5A5A5A5A5AULL));
      }
      q.pop();
    }
    assert(q.front() == nullptr);
  });

  prod.join();
  cons.join();
}

} // namespace

int main() {
  test_layout_and_zero_init();
  test_rewind_and_aborted_alloc();
  test_randomized_against_reference();
  test_multithreaded();
  std::printf("SPSCVarQueue tests passed\n");
  return 0;
}
