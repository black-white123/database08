/**
 * index_iterator.cpp
 */
#include <cassert>

#include "storage/index/index_iterator.h"

namespace bustub {

/*
 * NOTE: you can change the destructor/constructor method here
 * set your own input parameters
 */
INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator() = default;

INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator(BufferPoolManager *bpm, Page *page, int index)
    : bpm_(bpm), page_(page), index_(index) {}

INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator(IndexIterator &&other) noexcept
    : bpm_(other.bpm_), page_(other.page_), index_(other.index_) {
  other.bpm_ = nullptr;
  other.page_ = nullptr;
  other.index_ = 0;
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator=(IndexIterator &&other) noexcept -> INDEXITERATOR_TYPE & {
  if (this != &other) {
    if (page_ != nullptr) {
      page_->RUnlatch();
      bpm_->UnpinPage(page_->GetPageId(), false);
    }
    bpm_ = other.bpm_;
    page_ = other.page_;
    index_ = other.index_;
    other.bpm_ = nullptr;
    other.page_ = nullptr;
    other.index_ = 0;
  }
  return *this;
}

INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::~IndexIterator() {  // NOLINT
  if (page_ != nullptr) {
    page_->RUnlatch();
    bpm_->UnpinPage(page_->GetPageId(), false);
    page_ = nullptr;
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::IsEnd() -> bool { return page_ == nullptr; }

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator*() -> const MappingType & {
  auto *leaf = reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator> *>(page_->GetData());
  return leaf->GetItem(index_);
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator++() -> INDEXITERATOR_TYPE & {
  if (IsEnd()) {
    return *this;
  }
  auto *leaf = reinterpret_cast<BPlusTreeLeafPage<KeyType, ValueType, KeyComparator> *>(page_->GetData());
  if (index_ + 1 < leaf->GetSize()) {
    index_++;
    return *this;
  }
  page_id_t next_id = leaf->GetNextPageId();
  if (next_id != INVALID_PAGE_ID) {
    Page *next_page = bpm_->FetchPage(next_id);
    next_page->RLatch();
    page_->RUnlatch();
    bpm_->UnpinPage(page_->GetPageId(), false);
    page_ = next_page;
    index_ = 0;
  } else {
    page_->RUnlatch();
    bpm_->UnpinPage(page_->GetPageId(), false);
    page_ = nullptr;
    index_ = 0;
  }
  return *this;
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator==(const IndexIterator &itr) const -> bool {
  if (page_ == nullptr && itr.page_ == nullptr) {
    return true;
  }
  if (page_ == nullptr || itr.page_ == nullptr) {
    return false;
  }
  return page_->GetPageId() == itr.page_->GetPageId() && index_ == itr.index_;
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator!=(const IndexIterator &itr) const -> bool { return !(*this == itr); }

template class IndexIterator<GenericKey<4>, RID, GenericComparator<4>>;

template class IndexIterator<GenericKey<8>, RID, GenericComparator<8>>;

template class IndexIterator<GenericKey<16>, RID, GenericComparator<16>>;

template class IndexIterator<GenericKey<32>, RID, GenericComparator<32>>;

template class IndexIterator<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
