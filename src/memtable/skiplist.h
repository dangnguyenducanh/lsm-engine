// Skip list (Pugh, "Skip lists: a probabilistic alternative to balanced trees", CACM 33(6), 1990).
//
// Concurrency contract: ONE writer thread calls Insert(); any number of reader threads may traverse
// at the same time without locks. Why that is safe: a node is fully initialised (its entry bytes and
// all its next pointers) before it is published with a release store into its predecessor's next
// pointer, and readers follow next pointers with acquire loads. Nodes are never removed or modified
// after publication, and memory is only freed when the whole list (arena) dies.
//
// Entries are opaque byte strings (the memtable's `varint32 klen | internal_key | varint32 vlen | value`)
// copied into the arena right behind the node's pointer array, p = 1/4, max height 12 (SPEC 4.5).
#pragma once
#include <atomic>
#include <cassert>
#include <cstring>

#include "util/arena.h"
#include "util/random.h"

namespace lsm {

// Cmp: struct with `int operator()(const char* a, const char* b) const` over two entries.
template <class Cmp>
class SkipList {
 public:
  static constexpr int kMaxHeight = 12;

 private:
  struct Node;

 public:

  SkipList(Cmp cmp, Arena* arena) : cmp_(cmp), arena_(arena), rnd_(0xdeadbeef), head_(NewNode(nullptr, 0, kMaxHeight)) {
    for (int i = 0; i < kMaxHeight; i++) head_->SetNext(i, nullptr);
  }

  // Copies [entry, entry+len) into the arena. Requires: no equal entry present (internal keys carry
  // a unique sequence number); single writer.
  void Insert(const char* entry, size_t len) {
    Node* prev[kMaxHeight];
    Node* x = FindGreaterOrEqual(entry, prev);
    assert(x == nullptr || cmp_(x->entry(), entry) != 0);
    const int height = RandomHeight();
    const int cur = max_height_.load(std::memory_order_relaxed);
    if (height > cur) {
      for (int i = cur; i < height; i++) prev[i] = head_;
      // A reader that sees the new height before the links just finds head's null next: harmless.
      max_height_.store(height, std::memory_order_relaxed);
    }
    x = NewNode(entry, len, height);
    for (int i = 0; i < height; i++) {
      x->NoBarrierSetNext(i, prev[i]->NoBarrierNext(i));  // x not visible yet: relaxed is enough
      prev[i]->SetNext(i, x);                             // publish bottom-up with release
    }
  }

  class Iterator {
   public:
    explicit Iterator(const SkipList* l) : list_(l) {}
    bool Valid() const { return node_ != nullptr; }
    const char* entry() const { return node_->entry(); }
    void Next() { node_ = node_->Next(0); }
    void Seek(const char* target) { node_ = list_->FindGreaterOrEqual(target, nullptr); }
    void SeekToFirst() { node_ = list_->head_->Next(0); }

   private:
    const SkipList* list_;
    Node* node_ = nullptr;
  };

 private:
  struct alignas(8) Node {
    int height;
    // `height` atomic pointers follow this header in memory, then the entry bytes.
    std::atomic<Node*>* nexts() { return reinterpret_cast<std::atomic<Node*>*>(this + 1); }
    const char* entry() { return reinterpret_cast<const char*>(nexts() + height); }
    Node* Next(int n) { return nexts()[n].load(std::memory_order_acquire); }
    void SetNext(int n, Node* x) { nexts()[n].store(x, std::memory_order_release); }
    Node* NoBarrierNext(int n) { return nexts()[n].load(std::memory_order_relaxed); }
    void NoBarrierSetNext(int n, Node* x) { nexts()[n].store(x, std::memory_order_relaxed); }
  };
  static_assert(sizeof(Node) % alignof(std::atomic<Node*>) == 0, "pointer array must follow the header aligned");

  Node* NewNode(const char* entry, size_t len, int height) {
    char* mem = arena_->AllocateAligned(sizeof(Node) + sizeof(std::atomic<Node*>) * static_cast<size_t>(height) + len);
    Node* n = reinterpret_cast<Node*>(mem);
    n->height = height;
    for (int i = 0; i < height; i++) new (&n->nexts()[i]) std::atomic<Node*>(nullptr);
    if (len) std::memcpy(const_cast<char*>(n->entry()), entry, len);
    return n;
  }

  int RandomHeight() {
    int h = 1;
    while (h < kMaxHeight && rnd_.Next() % 4 == 0) h++;  // p = 1/4
    return h;
  }

  // First node with entry >= target; records the last node < target at each level in prev (if given).
  Node* FindGreaterOrEqual(const char* target, Node** prev) const {
    Node* x = head_;
    int level = max_height_.load(std::memory_order_relaxed) - 1;
    while (true) {
      Node* next = x->Next(level);
      if (next != nullptr && cmp_(next->entry(), target) < 0) {
        x = next;
      } else {
        if (prev) prev[level] = x;
        if (level == 0) return next;
        level--;
      }
    }
  }

  Cmp cmp_;
  Arena* arena_;
  Random rnd_;  // only the writer touches it
  Node* const head_;
  std::atomic<int> max_height_{1};
};

}  // namespace lsm
