// MergingIterator: k-way merge of child iterators in internal-key order using a binary min-heap of
// child indices. Every internal key is unique (it carries a sequence number), so no tie rule is needed.
#pragma once
#include <memory>
#include <vector>

#include "table/internal_iterator.h"

namespace lsm {

std::unique_ptr<InternalIterator> NewMergingIterator(std::vector<std::unique_ptr<InternalIterator>> children);

}  // namespace lsm
