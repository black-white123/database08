#include <string>

#include "common/exception.h"
#include "common/logger.h"
#include "common/rid.h"
#include "storage/index/b_plus_tree.h"
#include "storage/page/header_page.h"

namespace bustub {
INDEX_TEMPLATE_ARGUMENTS
BPLUSTREE_TYPE::BPlusTree(std::string name, BufferPoolManager *buffer_pool_manager, const KeyComparator &comparator,
                          int leaf_max_size, int internal_max_size)
    : index_name_(std::move(name)),
      root_page_id_(INVALID_PAGE_ID),
      buffer_pool_manager_(buffer_pool_manager),
      comparator_(comparator),
      leaf_max_size_(leaf_max_size),
      internal_max_size_(internal_max_size) {}

/*
 * Helper function to decide whether current b+tree is empty
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmpty() const -> bool { return root_page_id_ == INVALID_PAGE_ID; }

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FindLeafPageOptimistic(const KeyType &key, bool left_most, bool write_leaf) -> Page * {
  root_page_id_latch_.RLock();
  if (root_page_id_ == INVALID_PAGE_ID) {
    root_page_id_latch_.RUnlock();
    return nullptr;
  }

  Page *curr = buffer_pool_manager_->FetchPage(root_page_id_);
  curr->RLatch();
  auto *node = reinterpret_cast<BPlusTreePage *>(curr->GetData());

  if (node->IsLeafPage()) {
    if (write_leaf) {
      curr->RUnlatch();
      curr->WLatch();
    }
    root_page_id_latch_.RUnlock();
    return curr;
  }

  root_page_id_latch_.RUnlock();

  while (!node->IsLeafPage()) {
    auto *internal = reinterpret_cast<InternalPage *>(node);
    page_id_t child_id = left_most ? internal->ValueAt(0) : internal->Lookup(key, comparator_);
    Page *child = buffer_pool_manager_->FetchPage(child_id);
    child->RLatch();
    auto *child_node = reinterpret_cast<BPlusTreePage *>(child->GetData());

    if (child_node->IsLeafPage()) {
      if (write_leaf) {
        child->RUnlatch();
        child->WLatch();
      }
      curr->RUnlatch();
      buffer_pool_manager_->UnpinPage(curr->GetPageId(), false);
      return child;
    }

    curr->RUnlatch();
    buffer_pool_manager_->UnpinPage(curr->GetPageId(), false);
    curr = child;
    node = child_node;
  }

  return curr;
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ReleasePageSet(std::deque<Page *> *page_set, bool dirty, bool &root_latched) {
  while (!page_set->empty()) {
    Page *p = page_set->front();
    page_set->pop_front();
    p->WUnlatch();
    buffer_pool_manager_->UnpinPage(p->GetPageId(), dirty);
  }
  if (root_latched) {
    root_page_id_latch_.WUnlock();
    root_latched = false;
  }
}

/*****************************************************************************
 * SEARCH
 *****************************************************************************/
/*
 * Return the only value that associated with input key
 * This method is used for point query
 * @return : true means key exists
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValue(const KeyType &key, std::vector<ValueType> *result, Transaction *transaction) -> bool {
  Page *leaf_page = FindLeafPageOptimistic(key, false, false);
  if (leaf_page == nullptr) {
    return false;
  }

  auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  ValueType val;
  bool found = leaf->Lookup(key, &val, comparator_);
  if (found && result != nullptr) {
    result->push_back(val);
  }

  leaf_page->RUnlatch();
  buffer_pool_manager_->UnpinPage(leaf_page->GetPageId(), false);
  return found;
}

/*****************************************************************************
 * INSERTION
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::InsertIntoParent(size_t child_idx, const KeyType &key, BPlusTreePage *new_node,
                                      std::deque<Page *> *page_set) {
  auto *old_node = reinterpret_cast<BPlusTreePage *>((*page_set)[child_idx]->GetData());
  if (old_node->IsRootPage()) {
    page_id_t new_root_id;
    Page *new_root_page = buffer_pool_manager_->NewPage(&new_root_id);
    auto *new_root = reinterpret_cast<InternalPage *>(new_root_page->GetData());
    new_root->Init(new_root_id, INVALID_PAGE_ID, internal_max_size_);
    new_root->PopulateNewRoot(old_node->GetPageId(), key, new_node->GetPageId());

    old_node->SetParentPageId(new_root_id);
    new_node->SetParentPageId(new_root_id);

    root_page_id_ = new_root_id;
    UpdateRootPageId(0);
    buffer_pool_manager_->UnpinPage(new_root_id, true);
    return;
  }

  Page *parent_page = (*page_set)[child_idx - 1];
  auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());

  if (parent->GetSize() < parent->GetMaxSize()) {
    parent->InsertNodeAfter(old_node->GetPageId(), key, new_node->GetPageId());
    new_node->SetParentPageId(parent->GetPageId());
    return;
  }

  // Split full internal parent without writing past array_[max_size_ - 1].
  page_id_t new_internal_id;
  Page *new_internal_page = buffer_pool_manager_->NewPage(&new_internal_id);
  auto *new_internal = reinterpret_cast<InternalPage *>(new_internal_page->GetData());
  new_internal->Init(new_internal_id, parent->GetParentPageId(), internal_max_size_);

  new_node->SetParentPageId(parent->GetPageId());
  KeyType up_key =
      parent->InsertAndSplit(old_node->GetPageId(), key, new_node->GetPageId(), new_internal, buffer_pool_manager_);

  InsertIntoParent(child_idx - 1, up_key, new_internal, page_set);
  buffer_pool_manager_->UnpinPage(new_internal_id, true);
}

/*
 * Insert constant key & value pair into b+ tree
 * if current tree is empty, start new tree, update root page id and insert
 * entry, otherwise insert into leaf page.
 * @return: since we only support unique key, if user try to insert duplicate
 * keys return false, otherwise return true.
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Insert(const KeyType &key, const ValueType &value, Transaction *transaction) -> bool {
  // Optimistic path: RLatch crab down to parent, WLatch leaf if it cannot split.
  Page *opt_leaf_page = FindLeafPageOptimistic(key, false, true);
  if (opt_leaf_page != nullptr) {
    auto *opt_leaf = reinterpret_cast<LeafPage *>(opt_leaf_page->GetData());
    if (opt_leaf->GetSize() < opt_leaf->GetMaxSize() - 1) {
      int res = opt_leaf->Insert(key, value, comparator_);
      bool inserted = (res != -1);
      opt_leaf_page->WUnlatch();
      buffer_pool_manager_->UnpinPage(opt_leaf_page->GetPageId(), inserted);
      return inserted;
    }
    opt_leaf_page->WUnlatch();
    buffer_pool_manager_->UnpinPage(opt_leaf_page->GetPageId(), false);
  }

  // Pessimistic path: WLatch crabbing from root_page_id_latch_.
  std::deque<Page *> local_page_set;
  std::deque<Page *> *page_set = (transaction != nullptr) ? transaction->GetPageSet().get() : &local_page_set;
  page_set->clear();

  root_page_id_latch_.WLock();
  bool root_latched = true;

  if (root_page_id_ == INVALID_PAGE_ID) {
    page_id_t new_root_id;
    Page *root_page = buffer_pool_manager_->NewPage(&new_root_id);
    auto *root_leaf = reinterpret_cast<LeafPage *>(root_page->GetData());
    root_leaf->Init(new_root_id, INVALID_PAGE_ID, leaf_max_size_);
    root_leaf->Insert(key, value, comparator_);

    root_page_id_ = new_root_id;
    UpdateRootPageId(header_record_created_ ? 0 : 1);
    header_record_created_ = true;

    buffer_pool_manager_->UnpinPage(new_root_id, true);
    root_page_id_latch_.WUnlock();
    return true;
  }

  Page *curr = buffer_pool_manager_->FetchPage(root_page_id_);
  curr->WLatch();
  page_set->push_back(curr);
  auto *node = reinterpret_cast<BPlusTreePage *>(curr->GetData());

  while (!node->IsLeafPage()) {
    auto *internal = reinterpret_cast<InternalPage *>(node);
    page_id_t child_id = internal->Lookup(key, comparator_);
    Page *child_page = buffer_pool_manager_->FetchPage(child_id);
    child_page->WLatch();
    auto *child_node = reinterpret_cast<BPlusTreePage *>(child_page->GetData());

    bool is_safe = child_node->IsLeafPage() ? (child_node->GetSize() < child_node->GetMaxSize() - 1)
                                            : (child_node->GetSize() < child_node->GetMaxSize());
    if (is_safe) {
      ReleasePageSet(page_set, false, root_latched);
    }

    page_set->push_back(child_page);
    curr = child_page;
    node = child_node;
  }

  auto *leaf = reinterpret_cast<LeafPage *>(node);
  int new_size = leaf->Insert(key, value, comparator_);
  if (new_size == -1) {
    ReleasePageSet(page_set, false, root_latched);
    return false;
  }

  if (new_size < leaf->GetMaxSize()) {
    ReleasePageSet(page_set, true, root_latched);
    return true;
  }

  // Leaf reached max_size_ -> split.
  page_id_t new_leaf_id;
  Page *new_leaf_page = buffer_pool_manager_->NewPage(&new_leaf_id);
  auto *new_leaf = reinterpret_cast<LeafPage *>(new_leaf_page->GetData());
  new_leaf->Init(new_leaf_id, leaf->GetParentPageId(), leaf_max_size_);
  leaf->MoveHalfTo(new_leaf);

  InsertIntoParent(page_set->size() - 1, new_leaf->KeyAt(0), new_leaf, page_set);
  buffer_pool_manager_->UnpinPage(new_leaf_id, true);
  ReleasePageSet(page_set, true, root_latched);
  return true;
}

/*****************************************************************************
 * REMOVE
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::CoalesceOrRedistribute(size_t node_idx, std::deque<Page *> *page_set,
                                            std::unordered_set<page_id_t> *deleted_pages) {
  Page *curr_page = (*page_set)[node_idx];
  auto *node = reinterpret_cast<BPlusTreePage *>(curr_page->GetData());

  if (node->IsRootPage()) {
    if (node->IsLeafPage()) {
      if (node->GetSize() == 0) {
        deleted_pages->insert(node->GetPageId());
        root_page_id_ = INVALID_PAGE_ID;
        UpdateRootPageId(0);
      }
    } else if (node->GetSize() == 1) {
      auto *root_internal = reinterpret_cast<InternalPage *>(node);
      page_id_t new_root_id = root_internal->ValueAt(0);
      bool already_held = false;
      for (Page *p : *page_set) {
        if (p->GetPageId() == new_root_id) {
          reinterpret_cast<BPlusTreePage *>(p->GetData())->SetParentPageId(INVALID_PAGE_ID);
          already_held = true;
          break;
        }
      }
      if (!already_held) {
        Page *new_root_page = buffer_pool_manager_->FetchPage(new_root_id);
        new_root_page->WLatch();
        auto *new_root = reinterpret_cast<BPlusTreePage *>(new_root_page->GetData());
        new_root->SetParentPageId(INVALID_PAGE_ID);
        new_root_page->WUnlatch();
        buffer_pool_manager_->UnpinPage(new_root_id, true);
      }

      root_page_id_ = new_root_id;
      UpdateRootPageId(0);
      deleted_pages->insert(node->GetPageId());
    }
    return;
  }

  if (node->GetSize() >= node->GetMinSize()) {
    return;
  }

  Page *parent_page = (*page_set)[node_idx - 1];
  auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());
  int idx = parent->ValueIndex(node->GetPageId());
  int sib_idx = (idx == 0) ? 1 : (idx - 1);

  page_id_t sib_id = parent->ValueAt(sib_idx);
  Page *sib_page = buffer_pool_manager_->FetchPage(sib_id);
  sib_page->WLatch();
  auto *sib_node = reinterpret_cast<BPlusTreePage *>(sib_page->GetData());

  if (sib_node->GetSize() > sib_node->GetMinSize()) {
    // Redistribute (borrow one entry from sibling).
    if (node->IsLeafPage()) {
      auto *leaf_node = reinterpret_cast<LeafPage *>(node);
      auto *leaf_sib = reinterpret_cast<LeafPage *>(sib_node);
      if (sib_idx < idx) {
        leaf_sib->MoveLastToFrontOf(leaf_node);
        parent->SetKeyAt(idx, leaf_node->KeyAt(0));
      } else {
        leaf_sib->MoveFirstToEndOf(leaf_node);
        parent->SetKeyAt(sib_idx, leaf_sib->KeyAt(0));
      }
    } else {
      auto *int_node = reinterpret_cast<InternalPage *>(node);
      auto *int_sib = reinterpret_cast<InternalPage *>(sib_node);
      if (sib_idx < idx) {
        KeyType new_sep = int_sib->MoveLastToFrontOf(int_node, parent->KeyAt(idx), buffer_pool_manager_);
        parent->SetKeyAt(idx, new_sep);
      } else {
        KeyType new_sep = int_sib->MoveFirstToEndOf(int_node, parent->KeyAt(sib_idx), buffer_pool_manager_);
        parent->SetKeyAt(sib_idx, new_sep);
      }
    }
    sib_page->WUnlatch();
    buffer_pool_manager_->UnpinPage(sib_id, true);
    return;
  }

  // Coalesce (merge right node into left node).
  int right_idx = (sib_idx < idx) ? idx : sib_idx;
  Page *left_page = (sib_idx < idx) ? sib_page : curr_page;
  Page *right_page = (sib_idx < idx) ? curr_page : sib_page;
  auto *left_node = reinterpret_cast<BPlusTreePage *>(left_page->GetData());
  auto *right_node = reinterpret_cast<BPlusTreePage *>(right_page->GetData());

  if (left_node->IsLeafPage()) {
    reinterpret_cast<LeafPage *>(right_node)->MoveAllTo(reinterpret_cast<LeafPage *>(left_node));
  } else {
    reinterpret_cast<InternalPage *>(right_node)
        ->MoveAllTo(reinterpret_cast<InternalPage *>(left_node), parent->KeyAt(right_idx), buffer_pool_manager_);
  }

  parent->Remove(right_idx);
  deleted_pages->insert(right_node->GetPageId());

  sib_page->WUnlatch();
  buffer_pool_manager_->UnpinPage(sib_id, true);

  CoalesceOrRedistribute(node_idx - 1, page_set, deleted_pages);
}

/*
 * Delete key & value pair associated with input key
 * If current tree is empty, return immdiately.
 * If not, User needs to first find the right leaf page as deletion target, then
 * delete entry from leaf page. Remember to deal with redistribute or merge if
 * necessary.
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Remove(const KeyType &key, Transaction *transaction) {
  // Optimistic path: RLatch crab down to parent, WLatch leaf if safe or key absent.
  Page *opt_leaf_page = FindLeafPageOptimistic(key, false, true);
  if (opt_leaf_page == nullptr) {
    return;
  }

  auto *opt_leaf = reinterpret_cast<LeafPage *>(opt_leaf_page->GetData());
  int min_keep = opt_leaf->IsRootPage() ? 1 : opt_leaf->GetMinSize();
  if (opt_leaf->GetSize() > min_keep) {
    int res = opt_leaf->RemoveAndDeleteRecord(key, comparator_);
    opt_leaf_page->WUnlatch();
    buffer_pool_manager_->UnpinPage(opt_leaf_page->GetPageId(), res != -1);
    return;
  }

  ValueType dummy;
  if (!opt_leaf->Lookup(key, &dummy, comparator_)) {
    opt_leaf_page->WUnlatch();
    buffer_pool_manager_->UnpinPage(opt_leaf_page->GetPageId(), false);
    return;
  }

  opt_leaf_page->WUnlatch();
  buffer_pool_manager_->UnpinPage(opt_leaf_page->GetPageId(), false);

  // Pessimistic path: WLatch crabbing from root_page_id_latch_.
  std::deque<Page *> local_page_set;
  std::unordered_set<page_id_t> local_deleted_pages;
  std::deque<Page *> *page_set = (transaction != nullptr) ? transaction->GetPageSet().get() : &local_page_set;
  std::unordered_set<page_id_t> *deleted_pages =
      (transaction != nullptr) ? transaction->GetDeletedPageSet().get() : &local_deleted_pages;
  page_set->clear();
  deleted_pages->clear();

  root_page_id_latch_.WLock();
  bool root_latched = true;

  if (root_page_id_ == INVALID_PAGE_ID) {
    root_page_id_latch_.WUnlock();
    return;
  }

  Page *curr = buffer_pool_manager_->FetchPage(root_page_id_);
  curr->WLatch();
  page_set->push_back(curr);
  auto *node = reinterpret_cast<BPlusTreePage *>(curr->GetData());

  while (!node->IsLeafPage()) {
    auto *internal = reinterpret_cast<InternalPage *>(node);
    page_id_t child_id = internal->Lookup(key, comparator_);
    Page *child_page = buffer_pool_manager_->FetchPage(child_id);
    child_page->WLatch();
    auto *child_node = reinterpret_cast<BPlusTreePage *>(child_page->GetData());

    if (child_node->GetSize() > child_node->GetMinSize()) {
      ReleasePageSet(page_set, false, root_latched);
    }

    page_set->push_back(child_page);
    curr = child_page;
    node = child_node;
  }

  auto *leaf = reinterpret_cast<LeafPage *>(node);
  int res = leaf->RemoveAndDeleteRecord(key, comparator_);
  if (res == -1) {
    ReleasePageSet(page_set, false, root_latched);
    return;
  }

  if (leaf->IsRootPage() ? (leaf->GetSize() == 0) : (leaf->GetSize() < leaf->GetMinSize())) {
    CoalesceOrRedistribute(page_set->size() - 1, page_set, deleted_pages);
  }

  ReleasePageSet(page_set, true, root_latched);

  // Delete pages only after all pins and latches have been released.
  for (page_id_t pid : *deleted_pages) {
    buffer_pool_manager_->DeletePage(pid);
  }
  deleted_pages->clear();
}

/*****************************************************************************
 * INDEX ITERATOR
 *****************************************************************************/
/*
 * Input parameter is void, find the leaftmost leaf page first, then construct
 * index iterator
 * @return : index iterator
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin() -> INDEXITERATOR_TYPE {
  KeyType unused{};
  Page *leaf_page = FindLeafPageOptimistic(unused, true, false);
  if (leaf_page == nullptr) {
    return End();
  }
  auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  if (leaf->GetSize() == 0) {
    leaf_page->RUnlatch();
    buffer_pool_manager_->UnpinPage(leaf_page->GetPageId(), false);
    return End();
  }
  return INDEXITERATOR_TYPE(buffer_pool_manager_, leaf_page, 0);
}

/*
 * Input parameter is low key, find the leaf page that contains the input key
 * first, then construct index iterator
 * @return : index iterator
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin(const KeyType &key) -> INDEXITERATOR_TYPE {
  Page *leaf_page = FindLeafPageOptimistic(key, false, false);
  if (leaf_page == nullptr) {
    return End();
  }
  auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  int idx = leaf->KeyIndex(key, comparator_);
  while (idx >= leaf->GetSize()) {
    page_id_t next_id = leaf->GetNextPageId();
    if (next_id == INVALID_PAGE_ID) {
      leaf_page->RUnlatch();
      buffer_pool_manager_->UnpinPage(leaf_page->GetPageId(), false);
      return End();
    }
    Page *next_page = buffer_pool_manager_->FetchPage(next_id);
    next_page->RLatch();
    leaf_page->RUnlatch();
    buffer_pool_manager_->UnpinPage(leaf_page->GetPageId(), false);
    leaf_page = next_page;
    leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
    idx = 0;
  }
  return INDEXITERATOR_TYPE(buffer_pool_manager_, leaf_page, idx);
}

/*
 * Input parameter is void, construct an index iterator representing the end
 * of the key/value pair in the leaf node
 * @return : index iterator
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::End() -> INDEXITERATOR_TYPE { return INDEXITERATOR_TYPE(); }

/**
 * @return Page id of the root of this tree
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetRootPageId() -> page_id_t {
  root_page_id_latch_.RLock();
  page_id_t root_id = root_page_id_;
  root_page_id_latch_.RUnlock();
  return root_id;
}

/*****************************************************************************
 * UTILITIES AND DEBUG
 *****************************************************************************/
/*
 * Update/Insert root page id in header page(where page_id = 0, header_page is
 * defined under include/page/header_page.h)
 * Call this method everytime root page id is changed.
 * @parameter: insert_record      defualt value is false. When set to true,
 * insert a record <index_name, root_page_id> into header page instead of
 * updating it.
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::UpdateRootPageId(int insert_record) {
  auto *header_page = static_cast<HeaderPage *>(buffer_pool_manager_->FetchPage(HEADER_PAGE_ID));
  if (insert_record != 0) {
    // create a new record<index_name + root_page_id> in header_page
    header_page->InsertRecord(index_name_, root_page_id_);
  } else {
    // update root_page_id in header_page
    header_page->UpdateRecord(index_name_, root_page_id_);
  }
  buffer_pool_manager_->UnpinPage(HEADER_PAGE_ID, true);
}

/*
 * This method is used for test only
 * Read data from file and insert one by one
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::InsertFromFile(const std::string &file_name, Transaction *transaction) {
  int64_t key;
  std::ifstream input(file_name);
  while (input) {
    input >> key;

    KeyType index_key;
    index_key.SetFromInteger(key);
    RID rid(key);
    Insert(index_key, rid, transaction);
  }
}
/*
 * This method is used for test only
 * Read data from file and remove one by one
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RemoveFromFile(const std::string &file_name, Transaction *transaction) {
  int64_t key;
  std::ifstream input(file_name);
  while (input) {
    input >> key;
    KeyType index_key;
    index_key.SetFromInteger(key);
    Remove(index_key, transaction);
  }
}

/**
 * This method is used for debug only, You don't need to modify
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Draw(BufferPoolManager *bpm, const std::string &outf) {
  if (IsEmpty()) {
    LOG_WARN("Draw an empty tree");
    return;
  }
  std::ofstream out(outf);
  out << "digraph G {" << std::endl;
  ToGraph(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_page_id_)->GetData()), bpm, out);
  out << "}" << std::endl;
  out.flush();
  out.close();
}

/**
 * This method is used for debug only, You don't need to modify
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Print(BufferPoolManager *bpm) {
  if (IsEmpty()) {
    LOG_WARN("Print an empty tree");
    return;
  }
  ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_page_id_)->GetData()), bpm);
}

/**
 * This method is used for debug only, You don't need to modify
 * @tparam KeyType
 * @tparam ValueType
 * @tparam KeyComparator
 * @param page
 * @param bpm
 * @param out
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToGraph(BPlusTreePage *page, BufferPoolManager *bpm, std::ofstream &out) const {
  std::string leaf_prefix("LEAF_");
  std::string internal_prefix("INT_");
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    // Print node name
    out << leaf_prefix << leaf->GetPageId();
    // Print node properties
    out << "[shape=plain color=green ";
    // Print data of the node
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    // Print data
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">P=" << leaf->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">" << "max_size=" << leaf->GetMaxSize()
        << ",min_size=" << leaf->GetMinSize() << ",size=" << leaf->GetSize() << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < leaf->GetSize(); i++) {
      out << "<TD>" << leaf->KeyAt(i) << "</TD>\n";
    }
    out << "</TR>";
    // Print table end
    out << "</TABLE>>];\n";
    // Print Leaf node link if there is a next page
    if (leaf->GetNextPageId() != INVALID_PAGE_ID) {
      out << leaf_prefix << leaf->GetPageId() << " -> " << leaf_prefix << leaf->GetNextPageId() << ";\n";
      out << "{rank=same " << leaf_prefix << leaf->GetPageId() << " " << leaf_prefix << leaf->GetNextPageId() << "};\n";
    }

    // Print parent links if there is a parent
    if (leaf->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << leaf->GetParentPageId() << ":p" << leaf->GetPageId() << " -> " << leaf_prefix
          << leaf->GetPageId() << ";\n";
    }
  } else {
    auto *inner = reinterpret_cast<InternalPage *>(page);
    // Print node name
    out << internal_prefix << inner->GetPageId();
    // Print node properties
    out << "[shape=plain color=pink ";
    // Print data of the node
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    // Print data
    out << "<TR><TD COLSPAN=\"" << inner->GetSize() << "\">P=" << inner->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << inner->GetSize() << "\">" << "max_size=" << inner->GetMaxSize()
        << ",min_size=" << inner->GetMinSize() << ",size=" << inner->GetSize() << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < inner->GetSize(); i++) {
      out << "<TD PORT=\"p" << inner->ValueAt(i) << "\">";
      if (i > 0) {
        out << inner->KeyAt(i);
      } else {
        out << " ";
      }
      out << "</TD>\n";
    }
    out << "</TR>";
    // Print table end
    out << "</TABLE>>];\n";
    // Print Parent link
    if (inner->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << inner->GetParentPageId() << ":p" << inner->GetPageId() << " -> " << internal_prefix
          << inner->GetPageId() << ";\n";
    }
    // Print leaves
    for (int i = 0; i < inner->GetSize(); i++) {
      auto child_page = reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(inner->ValueAt(i))->GetData());
      ToGraph(child_page, bpm, out);
      if (i > 0) {
        auto sibling_page = reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(inner->ValueAt(i - 1))->GetData());
        if (!sibling_page->IsLeafPage() && !child_page->IsLeafPage()) {
          out << "{rank=same " << internal_prefix << sibling_page->GetPageId() << " " << internal_prefix
              << child_page->GetPageId() << "};\n";
        }
        bpm->UnpinPage(sibling_page->GetPageId(), false);
      }
    }
  }
  bpm->UnpinPage(page->GetPageId(), false);
}

/**
 * This function is for debug only, you don't need to modify
 * @tparam KeyType
 * @tparam ValueType
 * @tparam KeyComparator
 * @param page
 * @param bpm
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToString(BPlusTreePage *page, BufferPoolManager *bpm) const {
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    std::cout << "Leaf Page: " << leaf->GetPageId() << " parent: " << leaf->GetParentPageId()
              << " next: " << leaf->GetNextPageId() << std::endl;
    for (int i = 0; i < leaf->GetSize(); i++) {
      std::cout << leaf->KeyAt(i) << ",";
    }
    std::cout << std::endl;
    std::cout << std::endl;
  } else {
    auto *internal = reinterpret_cast<InternalPage *>(page);
    std::cout << "Internal Page: " << internal->GetPageId() << " parent: " << internal->GetParentPageId() << std::endl;
    for (int i = 0; i < internal->GetSize(); i++) {
      std::cout << internal->KeyAt(i) << ": " << internal->ValueAt(i) << ",";
    }
    std::cout << std::endl;
    std::cout << std::endl;
    for (int i = 0; i < internal->GetSize(); i++) {
      ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(internal->ValueAt(i))->GetData()), bpm);
    }
  }
  bpm->UnpinPage(page->GetPageId(), false);
}

template class BPlusTree<GenericKey<4>, RID, GenericComparator<4>>;
template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>>;
template class BPlusTree<GenericKey<16>, RID, GenericComparator<16>>;
template class BPlusTree<GenericKey<32>, RID, GenericComparator<32>>;
template class BPlusTree<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
