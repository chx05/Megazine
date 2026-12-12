#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include "../megazine_engine.hpp"

constexpr bool GRANULAR_TRX = false;
constexpr bool ENFORCE_COMMIT_DURABILITY = false;
constexpr uint64_t PAGE_SIZE = 4096;

struct InputStock
{
	uint64_t item_code;
	uint32_t qty;
	uint32_t _pad;
};

struct InputOrder
{
	uint64_t order_code;
	uint64_t item_code;
	uint32_t qty;
	uint32_t _pad;
};

constexpr uint64_t WMS_BTREE_MAGIC = 0x574D534254524531ULL;

struct BTreeHeader
{
	uint64_t magic;
	page_index_t root_page;       // 0 = empty
	page_index_t first_leaf_page; // 0 = empty
	uint64_t items_count;
};
static_assert(sizeof(BTreeHeader) <= PAGE_SIZE);

struct StockEntry
{
	uint64_t item_code;
	uint32_t free_qty;
	uint32_t allocated_qty;
};
static_assert(sizeof(StockEntry) == 16);

constexpr uint64_t LEAF_CAP = 255;     // 16 + 255 * 16 = 4096
constexpr uint64_t INTERNAL_CAP = 254; // 16 + 254 * 8 + 255 * 8 = 4088

struct BTreeLeafNode
{
	uint32_t is_leaf; // 1
	uint32_t count;
	page_index_t next_leaf;
	StockEntry entries[LEAF_CAP];
};
static_assert(sizeof(BTreeLeafNode) == PAGE_SIZE);

struct BTreeInternalNode
{
	uint32_t is_leaf; // 0
	uint32_t count;   // separator keys count; children count = count + 1
	uint64_t _pad;
	uint64_t keys[INTERNAL_CAP];
	page_index_t children[INTERNAL_CAP + 1];
};
static_assert(sizeof(BTreeInternalNode) <= PAGE_SIZE);

struct PathFrame
{
	page_index_t page;
	uint32_t child_slot;
};

inline uint32_t leaf_lower_bound(BTreeLeafNode const* leaf, uint64_t key)
{
	uint32_t lo = 0;
	uint32_t hi = leaf->count;
	while (lo < hi)
	{
		uint32_t mid = lo + ((hi - lo) >> 1);
		if (leaf->entries[mid].item_code < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

inline uint32_t internal_child_index(BTreeInternalNode const* node, uint64_t key)
{
	uint32_t lo = 0;
	uint32_t hi = node->count;
	while (lo < hi)
	{
		uint32_t mid = lo + ((hi - lo) >> 1);
		if (key < node->keys[mid])
			hi = mid;
		else
			lo = mid + 1;
	}
	return lo;
}

void ensure_btree_initialized(TrxW& trx)
{
	if (trx.pages_count() > 0)
		return;

	page_index_t hdr_page_idx = trx.push_page();   // page 0
	page_index_t first_leaf_idx = trx.push_page(); // page 1

	auto hdr_raw = trx.get_mut_page(hdr_page_idx);
	std::memset(hdr_raw, 0, PAGE_SIZE);
	auto hdr = (BTreeHeader*)hdr_raw;
	hdr->magic = WMS_BTREE_MAGIC;
	hdr->root_page = first_leaf_idx;
	hdr->first_leaf_page = first_leaf_idx;
	hdr->items_count = 0;

	auto leaf_raw = trx.get_mut_page(first_leaf_idx);
	std::memset(leaf_raw, 0, PAGE_SIZE);
	auto leaf = (BTreeLeafNode*)leaf_raw;
	leaf->is_leaf = 1;
	leaf->count = 0;
	leaf->next_leaf = 0;
}

void insert_stock(TrxW& trx, uint64_t item_code, uint32_t qty)
{
	ensure_btree_initialized(trx);

	auto hdr = (BTreeHeader const*)trx.get_page(0);
	page_index_t old_root_page = hdr->root_page;
	page_index_t cur_page = old_root_page;

	PathFrame path[16];
	uint32_t depth = 0;

	for (;;)
	{
		uint8_t const* raw = trx.get_page(cur_page);
		uint32_t is_leaf = *(uint32_t const*)raw;
		if (is_leaf)
			break;

		auto node = (BTreeInternalNode const*)raw;
		uint32_t child_slot = internal_child_index(node, item_code);
		path[depth++] = { .page = cur_page, .child_slot = child_slot };
		cur_page = node->children[child_slot];
	}

	auto leaf = (BTreeLeafNode const*)trx.get_page(cur_page);
	uint32_t pos = leaf_lower_bound(leaf, item_code);

	if (pos < leaf->count && leaf->entries[pos].item_code == item_code)
	{
		auto mut_leaf = (BTreeLeafNode*)trx.get_mut_page(cur_page);
		mut_leaf->entries[pos].free_qty += qty;
		return;
	}

	if (leaf->count < LEAF_CAP)
	{
		auto mut_leaf = (BTreeLeafNode*)trx.get_mut_page(cur_page);
		if (pos < mut_leaf->count)
		{
			std::memmove(
				&mut_leaf->entries[pos + 1],
				&mut_leaf->entries[pos],
				(mut_leaf->count - pos) * sizeof(StockEntry)
			);
		}
		mut_leaf->entries[pos] = { .item_code = item_code, .free_qty = qty, .allocated_qty = 0 };
		mut_leaf->count++;

		auto mut_hdr = (BTreeHeader*)trx.get_mut_page(0);
		mut_hdr->items_count++;
		return;
	}

	// Leaf is full: split into [left_count] + [right_count]
	StockEntry tmp_entries[LEAF_CAP + 1];
	if (pos > 0)
		std::memcpy(tmp_entries, leaf->entries, pos * sizeof(StockEntry));
	tmp_entries[pos] = { .item_code = item_code, .free_qty = qty, .allocated_qty = 0 };
	if (pos < LEAF_CAP)
		std::memcpy(&tmp_entries[pos + 1], &leaf->entries[pos], (LEAF_CAP - pos) * sizeof(StockEntry));

	constexpr uint32_t left_count = (LEAF_CAP + 1) / 2;  // 128
	constexpr uint32_t right_count = (LEAF_CAP + 1) - left_count; // 128

	page_index_t right_leaf_page = trx.push_page();
	auto mut_left = (BTreeLeafNode*)trx.get_mut_page(cur_page);
	auto mut_right = (BTreeLeafNode*)trx.get_mut_page(right_leaf_page);
	std::memset(mut_right, 0, PAGE_SIZE);

	std::memcpy(mut_left->entries, tmp_entries, left_count * sizeof(StockEntry));
	mut_left->count = left_count;

	std::memcpy(mut_right->entries, &tmp_entries[left_count], right_count * sizeof(StockEntry));
	mut_right->is_leaf = 1;
	mut_right->count = right_count;
	mut_right->next_leaf = mut_left->next_leaf;
	mut_left->next_leaf = right_leaf_page;

	auto mut_hdr = (BTreeHeader*)trx.get_mut_page(0);
	mut_hdr->items_count++;

	uint64_t up_key = mut_right->entries[0].item_code;
	page_index_t up_right = right_leaf_page;

	while (depth > 0)
	{
		PathFrame frame = path[--depth];
		auto parent = (BTreeInternalNode const*)trx.get_page(frame.page);

		if (parent->count < INTERNAL_CAP)
		{
			auto mut_parent = (BTreeInternalNode*)trx.get_mut_page(frame.page);
			if (frame.child_slot < mut_parent->count)
			{
				std::memmove(
					&mut_parent->keys[frame.child_slot + 1],
					&mut_parent->keys[frame.child_slot],
					(mut_parent->count - frame.child_slot) * sizeof(uint64_t)
				);
				std::memmove(
					&mut_parent->children[frame.child_slot + 2],
					&mut_parent->children[frame.child_slot + 1],
					(mut_parent->count - frame.child_slot) * sizeof(page_index_t)
				);
			}
			mut_parent->keys[frame.child_slot] = up_key;
			mut_parent->children[frame.child_slot + 1] = up_right;
			mut_parent->count++;
			return;
		}

		// Internal node is full: split and push middle separator key up
		uint64_t tmp_keys[INTERNAL_CAP + 1];
		page_index_t tmp_children[INTERNAL_CAP + 2];

		if (frame.child_slot > 0)
			std::memcpy(tmp_keys, parent->keys, frame.child_slot * sizeof(uint64_t));
		tmp_keys[frame.child_slot] = up_key;
		if (frame.child_slot < INTERNAL_CAP)
			std::memcpy(&tmp_keys[frame.child_slot + 1], &parent->keys[frame.child_slot], (INTERNAL_CAP - frame.child_slot) * sizeof(uint64_t));

		std::memcpy(tmp_children, parent->children, (frame.child_slot + 1) * sizeof(page_index_t));
		tmp_children[frame.child_slot + 1] = up_right;
		if (frame.child_slot < INTERNAL_CAP)
			std::memcpy(&tmp_children[frame.child_slot + 2], &parent->children[frame.child_slot + 1], (INTERNAL_CAP - frame.child_slot) * sizeof(page_index_t));

		constexpr uint32_t mid = INTERNAL_CAP / 2; // 127
		constexpr uint32_t p_left_keys = mid;      // 127
		constexpr uint32_t p_right_keys = INTERNAL_CAP - mid; // 127

		page_index_t new_right_page = trx.push_page();
		auto mut_pleft = (BTreeInternalNode*)trx.get_mut_page(frame.page);
		auto mut_pright = (BTreeInternalNode*)trx.get_mut_page(new_right_page);
		std::memset(mut_pright, 0, PAGE_SIZE);

		mut_pleft->count = p_left_keys;
		std::memcpy(mut_pleft->keys, tmp_keys, p_left_keys * sizeof(uint64_t));
		std::memcpy(mut_pleft->children, tmp_children, (p_left_keys + 1) * sizeof(page_index_t));

		mut_pright->is_leaf = 0;
		mut_pright->count = p_right_keys;
		std::memcpy(mut_pright->keys, &tmp_keys[mid + 1], p_right_keys * sizeof(uint64_t));
		std::memcpy(mut_pright->children, &tmp_children[mid + 1], (p_right_keys + 1) * sizeof(page_index_t));

		up_key = tmp_keys[mid];
		up_right = new_right_page;
	}

	// Root split: create new root above old_root_page and up_right
	page_index_t new_root_page = trx.push_page();
	auto mut_root = (BTreeInternalNode*)trx.get_mut_page(new_root_page);
	std::memset(mut_root, 0, PAGE_SIZE);
	mut_root->is_leaf = 0;
	mut_root->count = 1;
	mut_root->keys[0] = up_key;
	mut_root->children[0] = old_root_page;
	mut_root->children[1] = up_right;

	mut_hdr = (BTreeHeader*)trx.get_mut_page(0);
	mut_hdr->root_page = new_root_page;
}

bool allocate_order(TrxW& trx, InputOrder const& order)
{
	if (trx.pages_count() == 0)
		return false;

	auto hdr = (BTreeHeader const*)trx.get_page(0);
	if (hdr->root_page == 0)
		return false;

	page_index_t cur_page = hdr->root_page;
	for (;;)
	{
		uint8_t const* raw = trx.get_page(cur_page);
		uint32_t is_leaf = *(uint32_t const*)raw;
		if (is_leaf)
		{
			auto leaf = (BTreeLeafNode const*)raw;
			uint32_t pos = leaf_lower_bound(leaf, order.item_code);
			if (pos >= leaf->count || leaf->entries[pos].item_code != order.item_code)
				return false;
			if (leaf->entries[pos].free_qty < order.qty)
				return false;

			auto mut_leaf = (BTreeLeafNode*)trx.get_mut_page(cur_page);
			mut_leaf->entries[pos].free_qty -= order.qty;
			mut_leaf->entries[pos].allocated_qty += order.qty;
			return true;
		}

		auto node = (BTreeInternalNode const*)raw;
		uint32_t child_slot = internal_child_index(node, order.item_code);
		cur_page = node->children[child_slot];
	}
}

template<typename T>
std::vector<T> load_binary_vec(char const* path)
{
	FILE* f = std::fopen(path, "rb");
	if (!f)
	{
		std::cerr << "Failed to open " << path << '\n';
		std::exit(1);
	}

	uint64_t count = 0;
	if (std::fread(&count, sizeof(uint64_t), 1, f) != 1)
	{
		std::cerr << "Failed to read count from " << path << '\n';
		std::exit(1);
	}

	std::vector<T> vec(count);
	if (count > 0 && std::fread(vec.data(), sizeof(T), count, f) != count)
	{
		std::cerr << "Failed to read records from " << path << '\n';
		std::exit(1);
	}

	std::fclose(f);
	return vec;
}

int main()
{
	std::ios::sync_with_stdio(false);

	auto stocks = load_binary_vec<InputStock>("stocks.bin");
	auto orders = load_binary_vec<InputOrder>("orders.bin");

	char const* db_path = "bench2_megazine.db";
	DeleteFileA(db_path);
	DeleteFileA("bench2_megazine.db.wal");

	auto db = Db::open(db_path, {
		.page_size = PAGE_SIZE,
		.initial_pages_capacity_reader = GRANULAR_TRX ? 8 : 256,
		.initial_pages_capacity_writer = GRANULAR_TRX ? 8 : 256,
		.initial_roots_pool_capacity = 5,
		.enforce_commit_durability = ENFORCE_COMMIT_DURABILITY,
		.threads_count = 1,
	});
	DEFER_close(db);

	// Benchmark 1: Import stocks
	auto t1_start = std::chrono::steady_clock::now();
	if (GRANULAR_TRX)
	{
		for (uint64_t i = 0; i < stocks.size(); i++)
		{
			auto trx = db.trx_w(0);
			DEFER_close(trx);
			insert_stock(trx, stocks[i].item_code, stocks[i].qty);
		}
	}
	else
	{
		auto trx = db.trx_w(0);
		DEFER_close(trx);
		for (uint64_t i = 0; i < stocks.size(); i++)
			insert_stock(trx, stocks[i].item_code, stocks[i].qty);
	}
	auto t1_end = std::chrono::steady_clock::now();

	// Benchmark 2: Alloc orders
	std::vector<InputOrder> rejected_orders;
	auto t2_start = std::chrono::steady_clock::now();
	if (GRANULAR_TRX)
	{
		for (uint64_t i = 0; i < orders.size(); i++)
		{
			auto trx = db.trx_w(0);
			DEFER_close(trx);
			if (!allocate_order(trx, orders[i]))
				rejected_orders.push_back(orders[i]);
		}
	}
	else
	{
		auto trx = db.trx_w(0);
		DEFER_close(trx);
		for (uint64_t i = 0; i < orders.size(); i++)
		{
			if (!allocate_order(trx, orders[i]))
				rejected_orders.push_back(orders[i]);
		}
	}
	auto t2_end = std::chrono::steady_clock::now();

	// Dump full stocks table via leaf chain (already sorted by item_code)
	std::cout << "[Stocks]\n";
	{
		auto trx = db.trx_r(0);
		DEFER_close(trx);
		if (trx.pages_count() > 0)
		{
			auto hdr = (BTreeHeader const*)trx.get_page(0);
			page_index_t leaf_idx = hdr->first_leaf_page;
			while (leaf_idx != 0)
			{
				auto leaf = (BTreeLeafNode const*)trx.get_page(leaf_idx);
				for (uint32_t i = 0; i < leaf->count; i++)
				{
					std::cout << leaf->entries[i].item_code << ' '
						<< leaf->entries[i].free_qty << ' '
						<< leaf->entries[i].allocated_qty << '\n';
				}
				leaf_idx = leaf->next_leaf;
			}
		}
	}

	std::cout << "[Rejected orders]\n";
	for (uint64_t i = 0; i < rejected_orders.size(); i++)
	{
		std::cout << rejected_orders[i].order_code << ' '
			<< rejected_orders[i].item_code << ' '
			<< rejected_orders[i].qty << '\n';
	}

	double import_ms = std::chrono::duration<double, std::milli>(t1_end - t1_start).count();
	double alloc_ms = std::chrono::duration<double, std::milli>(t2_end - t2_start).count();
	std::cout << "Import stocks: " << import_ms << " ms\n";
	std::cout << "Alloc orders:  " << alloc_ms << " ms\n";

	return 0;
}