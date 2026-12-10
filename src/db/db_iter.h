// DBIter: public forward iterator over user keys at a fixed sequence number (SPEC 4.11).
// It sits on a MergingIterator over memtables + the pinned Version's files. Internal order puts the
// newest version of a user key first, so per user key: take the first entry with seq <= snapshot; if
// it is a tombstone, skip every remaining entry of that key.
#pragma once
#include <memory>

#include "db/version.h"
#include "lsm/iterator.h"
#include "memtable/memtable.h"

namespace lsm {

std::unique_ptr<Iterator> NewDBIterator(std::unique_ptr<InternalIterator> internal, uint64_t snapshot_seq,
                                        std::shared_ptr<MemTable> mem, std::shared_ptr<MemTable> imm,
                                        std::shared_ptr<const Version> version);

}  // namespace lsm
