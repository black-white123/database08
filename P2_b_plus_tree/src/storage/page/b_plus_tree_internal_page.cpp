//===----------------------------------------------------------------------===//
//
//                         CMU-DB Project (15-445/645)
//                         ***DO NO SHARE PUBLICLY***
//
// Identification: src/page/b_plus_tree_internal_page.cpp
//
// Copyright (c) 2018, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <iostream>
#include <sstream>
#include <vector>

#include "common/exception.h"
#include "storage/page/b_plus_tree_internal_page.h"

namespace bustub {
/*****************************************************************************
 * HELPER METHODS AND UTILITIES
 *****************************************************************************/
/*
 * Init method after creating a new internal page
 * Including set page type, set current size, set page id, set parent id and set
 * max page size
 */
INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::Init(page_id_t page_id, page_id_t parent_id, int max_size) {
  SetPageType(IndexPageType::INTERNAL_PAGE);
  SetSize(0);
  SetPageId(page_id);
  SetParentPageId(parent_id);
  SetMaxSize(max_size);
}

/*
 * Helper method to get/set the key associated with input "index"(a.k.a
 * array offset)
 */
INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::KeyAt(int index) const -> KeyType { return array_[index].first; }

INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::SetKeyAt(int index, const KeyType &key) { array_[index].first = key; }

/*
 * Helper method to get the value associated with input "index"(a.k.a array
 * offset)
 */
INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::ValueAt(int index) const -> ValueType { return array_[index].second; }

INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::SetValueAt(int index, const ValueType &value) { array_[index].second = value; }

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::ValueIndex(const ValueType &value) const -> int {
  int size = GetSize();
  for (int i = 0; i < size; ++i) {
    if (array_[i].second == value) {
      return i;
    }
  }
  return -1;
}

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::Lookup(const KeyType &key, const KeyComparator &comparator) const -> ValueType {
  int left = 1;
  int right = GetSize() - 1;
  while (left <= right) {
    int mid = left + (right - left) / 2;
    int cmp = comparator(array_[mid].first, key);
    if (cmp == 0) {
      return array_[mid].second;
    }
    if (cmp < 0) {
      left = mid + 1;
    } else {
      right = mid - 1;
    }
  }
  return array_[left - 1].second;
}

INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::PopulateNewRoot(const ValueType &old_value, const KeyType &new_key,
                                                     const ValueType &new_value) {
  array_[0].second = old_value;
  array_[1].first = new_key;
  array_[1].second = new_value;
  SetSize(2);
}

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::InsertNodeAfter(const ValueType &old_value, const KeyType &new_key,
                                                     const ValueType &new_value) -> int {
  int insert_idx = ValueIndex(old_value) + 1;
  int size = GetSize();
  for (int i = size; i > insert_idx; --i) {
    array_[i] = array_[i - 1];
  }
  array_[insert_idx] = {new_key, new_value};
  IncreaseSize(1);
  return GetSize();
}

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::InsertAndSplit(const ValueType &old_value, const KeyType &new_key,
                                                    const ValueType &new_value, BPlusTreeInternalPage *recipient,
                                                    BufferPoolManager *buffer_pool_manager) -> KeyType {
  int size = GetSize();
  int insert_idx = ValueIndex(old_value) + 1;

  // Assemble the overflowed entries in a temporary buffer so we never write past array_[max_size_ - 1].
  std::vector<MappingType> temp(size + 1);
  for (int i = 0; i < insert_idx; ++i) {
    temp[i] = array_[i];
  }
  temp[insert_idx] = {new_key, new_value};
  for (int i = insert_idx; i < size; ++i) {
    temp[i + 1] = array_[i];
  }

  int total = size + 1;
  int left_size = total / 2;
  int right_size = total - left_size;

  for (int i = 0; i < left_size; ++i) {
    array_[i] = temp[i];
  }
  SetSize(left_size);

  KeyType middle_key = temp[left_size].first;
  for (int i = 0; i < right_size; ++i) {
    recipient->array_[i] = temp[left_size + i];
  }
  recipient->SetSize(right_size);

  for (int i = 0; i < right_size; ++i) {
    page_id_t child_id = recipient->ValueAt(i);
    auto *child = reinterpret_cast<BPlusTreePage *>(buffer_pool_manager->FetchPage(child_id)->GetData());
    child->SetParentPageId(recipient->GetPageId());
    buffer_pool_manager->UnpinPage(child_id, true);
  }

  return middle_key;
}

INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::Remove(int index) {
  int size = GetSize();
  for (int i = index; i < size - 1; ++i) {
    array_[i] = array_[i + 1];
  }
  IncreaseSize(-1);
}

INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::MoveAllTo(BPlusTreeInternalPage *recipient, const KeyType &middle_key,
                                               BufferPoolManager *buffer_pool_manager) {
  int start = recipient->GetSize();
  int size = GetSize();
  recipient->array_[start] = {middle_key, array_[0].second};
  for (int i = 1; i < size; ++i) {
    recipient->array_[start + i] = array_[i];
  }
  recipient->IncreaseSize(size);

  for (int i = 0; i < size; ++i) {
    page_id_t child_id = recipient->ValueAt(start + i);
    auto *child = reinterpret_cast<BPlusTreePage *>(buffer_pool_manager->FetchPage(child_id)->GetData());
    child->SetParentPageId(recipient->GetPageId());
    buffer_pool_manager->UnpinPage(child_id, true);
  }
  SetSize(0);
}

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::MoveFirstToEndOf(BPlusTreeInternalPage *recipient, const KeyType &middle_key,
                                                      BufferPoolManager *buffer_pool_manager) -> KeyType {
  int rsize = recipient->GetSize();
  recipient->array_[rsize] = {middle_key, array_[0].second};
  recipient->IncreaseSize(1);

  page_id_t moved_child_id = array_[0].second;
  auto *child = reinterpret_cast<BPlusTreePage *>(buffer_pool_manager->FetchPage(moved_child_id)->GetData());
  child->SetParentPageId(recipient->GetPageId());
  buffer_pool_manager->UnpinPage(moved_child_id, true);

  KeyType new_middle_key = array_[1].first;
  int size = GetSize();
  for (int i = 0; i < size - 1; ++i) {
    array_[i] = array_[i + 1];
  }
  IncreaseSize(-1);
  return new_middle_key;
}

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::MoveLastToFrontOf(BPlusTreeInternalPage *recipient, const KeyType &middle_key,
                                                       BufferPoolManager *buffer_pool_manager) -> KeyType {
  int size = GetSize();
  int rsize = recipient->GetSize();
  for (int i = rsize; i > 0; --i) {
    recipient->array_[i] = recipient->array_[i - 1];
  }
  recipient->array_[1].first = middle_key;
  recipient->array_[0].second = array_[size - 1].second;
  recipient->IncreaseSize(1);

  page_id_t moved_child_id = recipient->array_[0].second;
  auto *child = reinterpret_cast<BPlusTreePage *>(buffer_pool_manager->FetchPage(moved_child_id)->GetData());
  child->SetParentPageId(recipient->GetPageId());
  buffer_pool_manager->UnpinPage(moved_child_id, true);

  KeyType new_middle_key = array_[size - 1].first;
  IncreaseSize(-1);
  return new_middle_key;
}

// valuetype for internalNode should be page id_t
template class BPlusTreeInternalPage<GenericKey<4>, page_id_t, GenericComparator<4>>;
template class BPlusTreeInternalPage<GenericKey<8>, page_id_t, GenericComparator<8>>;
template class BPlusTreeInternalPage<GenericKey<16>, page_id_t, GenericComparator<16>>;
template class BPlusTreeInternalPage<GenericKey<32>, page_id_t, GenericComparator<32>>;
template class BPlusTreeInternalPage<GenericKey<64>, page_id_t, GenericComparator<64>>;
}  // namespace bustub
