# P2 — B+Tree Index

## 一、实验目标

在 BusTub 中实现基于磁盘页与缓冲池（P1 `BufferPoolManagerInstance`）的动态 B+ 树索引（仅支持唯一键），包含以下四个核心任务：

1. **Task 1 — B+Tree Pages**（`BPlusTreePage` / `BPlusTreeInternalPage` / `BPlusTreeLeafPage`）：实现父页面与内部/叶子页面的内存布局、getter/setter、容量阈值计算及内部查找/插入/分裂/合并/借键操作。
2. **Task 2 — B+Tree Data Structure**：实现单线程 B+ 树的点查（`GetValue`）、插入（`Insert`，含重复键校验与向上递归分裂）、删除（`Remove`，含借键重分配与合并及根节点收缩）和 `HeaderPage` 根页持久化。
3. **Task 3 — Index Iterator**（`IndexIterator`）：实现叶子层单向链表的范围扫描迭代器（`Begin()`、`Begin(key)`、`End()`、`IsEnd()`、`operator*()`、`operator++()`、`operator==()`/`!=()`）。
4. **Task 4 — Concurrent Index**：使用 **Latch Crabbing（锁抓取）+ 乐观/悲观双路径** 支持多线程并发读写，严禁使用全局大锁。

---

## 二、实验环境

| 项目 | 版本 / 说明 |
|---|---|
| 操作系统 | Ubuntu 24.04（WSL2） |
| 编译器 | GCC 13.3（Debug + AddressSanitizer） |
| 构建工具 | CMake 3.28 + GNU Make |
| 上游工程 | BusTub `v20221128-2022fall` |
| 底座依赖 | Project 1 `BufferPoolManagerInstance` + `LRUKReplacer` + `ExtendibleHashTable` |
| 测试与可视化工具 | GoogleTest、`clang-format`、`b_plus_tree_printer` + Graphviz `dot` |

---

## 三、实现要点

### 1. 页面内存布局与阈值设计（Task 1）

- **页头布局**：`BPlusTreePage` 占用 `data_[4096]` 前 24 字节（`page_type_`、`lsn_`、`size_`、`max_size_`、`parent_page_id_`、`page_id_`）；`BPlusTreeLeafPage` 额外占用 4 字节 `next_page_id_`（Header 共 28 字节），之后利用柔性数组 `array_[1]` 铺满剩余 4KB 空间。
- **`GetMinSize()` 规则**：
  - 叶子页面：`max_size_ / 2`（插入后达到 `max_size_` 时分裂，保证左右半区均至少有 `max_size_ / 2` 个键值对）；
  - 内部页面：`(max_size_ + 1) / 2`（内部节点最多保存 `max_size_` 个子指针，第 0 号槽键无效，保证 `max_size_ >= 3` 时节点至少半满）。
- **防止满页分裂越界**：当 `internal_max_size == INTERNAL_PAGE_SIZE` 时，内部页已占满 4KB，若直接向 `array_[max_size_]` 写入会踩坏 `Page` 元数据。因此在 `InsertAndSplit` 中先用临时 `std::vector<MappingType>` 拼出 `size + 1` 条记录再对半写回原页与新页，并同步更新迁移子节点的 `parent_page_id_`。

### 2. 插入分裂与删除重平衡（Task 2）

- **查找**：内部页对 `[1, size - 1]` 做二分查找；叶子页通过 `KeyIndex()`（`lower_bound` 二分）定位键位。
- **插入**：重复键返回 `false`；叶子节点 `size` 达到 `max_size_` 时分裂并将右半部首键提升至父节点；根分裂时新建 `InternalPage` 作为新根并调用 `UpdateRootPageId(0)` 持久化。
- **删除**：叶子不足 `GetMinSize()`（根节点仅在空时删除、内部根仅剩 1 个子节点时将子节点提升为新根）时，优先尝试向相邻兄弟借键（`Redistribute`）并更新父节点分隔键；无法借键时合并右节点到左节点（`Coalesce`），释放页面放在**全部解锁并 `UnpinPage` 之后**再调用 `DeletePage()`，避免 `pin_count_ > 0` 导致删页失败。

### 3. 索引迭代器（Task 3）

- `IndexIterator` 持有当前叶子 `Page *`（保持 `RLatch` 与 `pin`）及偏移 `index_`。
- `operator++()` 跨页时先 `FetchPage(next_id)` 并获取下一页 `RLatch()`，再释放当前页的 `RUnlatch()` 与 `UnpinPage()`；析构函数与移动赋值负责安全释放资源，防止重复解锁。

### 4. 并发 Latch Crabbing（Task 4）

- **锁序保证**：`BPlusTree` 仅新增 `ReaderWriterLatch root_page_id_latch_` 保护 `root_page_id_` 读写，严格遵循“先锁 `root_page_id_latch_`，再锁根节点，自上而下逐层获取子页锁”的顺序，消除死锁。
- **乐观路径 + 悲观回退**：
  - `GetValue` / `Begin` 全程使用读锁蟹行（获取子页 `RLatch` 后立即释放父页）。
  - `Insert` / `Remove` 先乐观走读锁蟹行到叶子父节点，给叶子加 `WLatch` 后释放父读锁；若叶子确定不会分裂/下溢（或键不存在/重复），直接完成并返回；否则释放叶子锁并回退到全程写锁的悲观路径。
- **安全节点判定与事务清理**：悲观路径中一旦子页安全（插入：`leaf` 为 `size < max_size - 1`、`internal` 为 `size < max_size`；删除：`size > GetMinSize()`），立即从上到下释放 `Transaction::GetPageSet()` 中所有祖先锁与 `root_page_id_latch_`。每次操作结束清空 `page_set` 和 `deleted_page_set`，兼容 `transaction == nullptr` 与单 `Transaction` 复用多次调用的场景。

---

## 四、遇到的问题与解决

| 现象 | 原因 | 解决 |
|---|---|---|
| 搭建底座跑 P1 用例时，`extendible_hash_table_test` 与 `buffer_pool_manager_instance_test` 触发 ASan `heap-buffer-overflow` | `database\1\P1_src` 未包含修改过的 `extendible_hash_table.h`，而 `extendible_hash_table.cpp` 构造函数未初始化 `global_depth_` 与 `num_buckets_`，Debug/ASan 下读到未初始化值导致目录越界 | 在 `~/bustub/src/container/hash/extendible_hash_table.cpp` 构造函数补全初始化列表 `: global_depth_(0), bucket_size_(bucket_size), num_buckets_(1)`（`database\1` 原目录保持不动），P1 全部 5 个用例通过 |
| 删除导致根内部节点收缩为 1 个子节点时存在潜在自锁风险 | 若待提升的新根恰好是仍在 `page_set` 中持锁的左节点，再次 `FetchPage` + `WLatch()` 会发生同一线程重入写锁死锁 | 在 `CoalesceOrRedistribute` 提升新根前先检查 `new_root_id` 是否已在 `page_set` 中；若已在则直接修改 `parent_page_id_`，否则再加锁更新 |
| `HeaderPage::InsertRecord` 在树清空后重插可能失败 | `HeaderPage` 对同一 `index_name_` 重复调用 `InsertRecord` 会返回 `false` | 用 `header_record_created_` 标记是否已写入 `HeaderPage`，后续新建根时改为调用 `UpdateRootPageId(0)` |
| Fall 2022 上游仓库测试文件差异 | `v20221128-2022fall` 中 B+ 树测试为 `insert`、`delete`、`concurrent` 与 `contention`（已用 `contention` 替代旧版教程中的 `sequential_scale_test`） | 对全部 4 组官方测试编译并开启 `--gtest_also_run_disabled_tests` 完成验证 |

---

## 五、测试结果与可视化

已通过 `make format`（`clang-format`）格式化检查，以下为格式化后重新编译并运行全部 4 组官方测试的真实终端结果（均在 Debug + AddressSanitizer 下运行）：

### 1. 插入与迭代器测试（`b_plus_tree_insert_test` — 3/3 PASSED）

![b_plus_tree_insert_test](images/test_insert.png)

### 2. 删除与合并/重分配测试（`b_plus_tree_delete_test` — 2/2 PASSED）

![b_plus_tree_delete_test](images/test_delete.png)

### 3. 多线程并发测试（`b_plus_tree_concurrent_test` — 5/5 PASSED，且 `--gtest_repeat=5` 连续 5 轮 25/25 稳定通过）

![b_plus_tree_concurrent_test](images/test_concurrent.png)

### 4. 高竞争 32 线程基准测试（`b_plus_tree_contention_test` — 2/2 PASSED）

![b_plus_tree_contention_test](images/test_contention.png)

### 5. `b_plus_tree_printer` 结构可视化（`4 4`，插入 `1..18` 后删除 `6`、`12`）

![btree_visual](images/btree_visual.png)

---

## 六、文件对应关系与复现方式

### 目录结构（仅包含 Project 2 改动源码）

```text
src/
├── include/storage/
│   ├── index/
│   │   ├── b_plus_tree.h
│   │   └── index_iterator.h
│   └── page/
│       ├── b_plus_tree_internal_page.h
│       ├── b_plus_tree_leaf_page.h
│       └── b_plus_tree_page.h
└── storage/
    ├── index/
    │   ├── b_plus_tree.cpp
    │   └── index_iterator.cpp
    └── page/
        ├── b_plus_tree_internal_page.cpp
        ├── b_plus_tree_leaf_page.cpp
        └── b_plus_tree_page.cpp
```

### 一键复现步骤（覆盖 P1 + P2 到 BusTub）

```bash
git clone --depth 1 --branch v20221128-2022fall https://github.com/cmu-db/bustub.git ~/bustub
# 1. 覆盖 P1 源码（并确保 ExtendibleHashTable 构造初始化 global_depth_(0), num_buckets_(1)）
# 2. 覆盖 P2 源码
cp -r src/* ~/bustub/src/
cd ~/bustub/build
cmake -DCMAKE_BUILD_TYPE=Debug -DCMAKE_POLICY_VERSION_MINIMUM=3.5 ..
make b_plus_tree_insert_test b_plus_tree_delete_test b_plus_tree_concurrent_test b_plus_tree_contention_test b_plus_tree_printer -j4
./test/b_plus_tree_insert_test --gtest_also_run_disabled_tests
./test/b_plus_tree_delete_test --gtest_also_run_disabled_tests
./test/b_plus_tree_concurrent_test --gtest_also_run_disabled_tests
./test/b_plus_tree_contention_test --gtest_also_run_disabled_tests
```
