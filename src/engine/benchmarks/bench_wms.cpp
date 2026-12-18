#include <algorithm>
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

constexpr uint64_t STOCK_EMPTY_KEY = 0;
constexpr uint64_t WMS_HEADER_MAGIC = 0x574D535441424C31ULL;

struct StockSlot
{
	uint64_t item_code;
	uint32_t free_qty;
	uint32_t allocated_qty;
};
static_assert(sizeof(StockSlot) == 16);

constexpr uint64_t SLOTS_PER_PAGE = PAGE_SIZE / sizeof(StockSlot); // 256
constexpr uint64_t INITIAL_SLOT_PAGES = 4;
constexpr uint64_t INITIAL_SLOTS_CAPACITY = INITIAL_SLOT_PAGES * SLOTS_PER_PAGE; // 1024 (power of 2)

struct DbHeader
{
	uint64_t magic;
	uint64_t slots_capacity;
	uint64_t items_count;
};

inline uint64_t hash_u64(uint64_t x)
{
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

inline uint64_t slot_page_index(uint64_t slot_idx)
{
	return 1 + (slot_idx >> 8);
}

inline uint64_t slot_in_page_index(uint64_t slot_idx)
{
	return slot_idx & (SLOTS_PER_PAGE - 1);
}

void ensure_db_initialized(TrxW& trx)
{
	if (trx.pages_count() > 0)
		return;

	trx.modify_file_size((1 + INITIAL_SLOT_PAGES) * PAGE_SIZE);

	auto hdr_page = trx.get_mut_page(0);
	std::memset(hdr_page, 0, PAGE_SIZE);
	auto hdr = (DbHeader*)hdr_page;
	hdr->magic = WMS_HEADER_MAGIC;
	hdr->slots_capacity = INITIAL_SLOTS_CAPACITY;
	hdr->items_count = 0;

	for (uint64_t p = 1; p <= INITIAL_SLOT_PAGES; p++)
		std::memset(trx.get_mut_page(p), 0, PAGE_SIZE);
}

void rehash_table(TrxW& trx, uint64_t new_capacity, std::vector<StockSlot>& scratch)
{
	auto old_hdr = (DbHeader const*)trx.get_page(0);
	uint64_t old_capacity = old_hdr->slots_capacity;
	uint64_t old_pages = old_capacity / SLOTS_PER_PAGE;

	if (old_pages > 0 && !trx.preload_pages(1, old_pages))
		std::exit(1);

	scratch.clear();
	scratch.reserve(old_hdr->items_count);

	for (uint64_t p = 1; p <= old_pages; p++)
	{
		auto page_slots = (StockSlot const*)trx.get_page(p);
		for (uint64_t j = 0; j < SLOTS_PER_PAGE; j++)
		{
			if (page_slots[j].item_code != STOCK_EMPTY_KEY)
				scratch.push_back(page_slots[j]);
		}
	}

	uint64_t new_pages = new_capacity / SLOTS_PER_PAGE;
	trx.modify_file_size((1 + new_pages) * PAGE_SIZE);

	for (uint64_t p = 1; p <= new_pages; p++)
		std::memset(trx.get_mut_page(p), 0, PAGE_SIZE);

	auto hdr = (DbHeader*)trx.get_mut_page(0);
	hdr->slots_capacity = new_capacity;

	uint64_t mask = new_capacity - 1;
	uint64_t cached_page_idx = UINT64_MAX;
	StockSlot* cached_page_ptr = nullptr;

	for (uint64_t i = 0; i < scratch.size(); i++)
	{
		uint64_t idx = hash_u64(scratch[i].item_code) & mask;
		for (;;)
		{
			uint64_t page_idx = slot_page_index(idx);
			if (page_idx != cached_page_idx)
			{
				cached_page_idx = page_idx;
				cached_page_ptr = (StockSlot*)trx.get_mut_page(page_idx);
			}

			uint64_t in_page = slot_in_page_index(idx);
			if (cached_page_ptr[in_page].item_code == STOCK_EMPTY_KEY)
			{
				cached_page_ptr[in_page] = scratch[i];
				break;
			}
			idx = (idx + 1) & mask;
		}
	}
}

void insert_stock(TrxW& trx, uint64_t item_code, uint32_t qty, std::vector<StockSlot>& rehash_scratch)
{
	ensure_db_initialized(trx);

	auto hdr = (DbHeader const*)trx.get_page(0);
	if ((hdr->items_count + 1) * 10 >= hdr->slots_capacity * 7)
	{
		rehash_table(trx, hdr->slots_capacity * 2, rehash_scratch);
		hdr = (DbHeader const*)trx.get_page(0);
	}

	uint64_t mask = hdr->slots_capacity - 1;
	uint64_t idx = hash_u64(item_code) & mask;
	uint64_t cached_page_idx = UINT64_MAX;
	StockSlot const* cached_page_ptr = nullptr;

	for (;;)
	{
		uint64_t page_idx = slot_page_index(idx);
		if (page_idx != cached_page_idx)
		{
			cached_page_idx = page_idx;
			cached_page_ptr = (StockSlot const*)trx.get_page(page_idx);
		}

		uint64_t in_page = slot_in_page_index(idx);
		if (cached_page_ptr[in_page].item_code == STOCK_EMPTY_KEY)
		{
			auto mut_slots = (StockSlot*)trx.get_mut_page(page_idx);
			mut_slots[in_page] = {
				.item_code = item_code,
				.free_qty = qty,
				.allocated_qty = 0,
			};
			auto mut_hdr = (DbHeader*)trx.get_mut_page(0);
			mut_hdr->items_count++;
			return;
		}

		if (cached_page_ptr[in_page].item_code == item_code)
		{
			auto mut_slots = (StockSlot*)trx.get_mut_page(page_idx);
			mut_slots[in_page].free_qty += qty;
			return;
		}

		idx = (idx + 1) & mask;
	}
}

bool allocate_order(TrxW& trx, InputOrder const& order)
{
	if (trx.pages_count() == 0)
		return false;

	auto hdr = (DbHeader const*)trx.get_page(0);
	uint64_t mask = hdr->slots_capacity - 1;
	uint64_t idx = hash_u64(order.item_code) & mask;
	uint64_t cached_page_idx = UINT64_MAX;
	StockSlot const* cached_page_ptr = nullptr;

	for (uint64_t steps = 0; steps < hdr->slots_capacity; steps++)
	{
		uint64_t page_idx = slot_page_index(idx);
		if (page_idx != cached_page_idx)
		{
			cached_page_idx = page_idx;
			cached_page_ptr = (StockSlot const*)trx.get_page(page_idx);
		}

		uint64_t in_page = slot_in_page_index(idx);
		auto const& slot = cached_page_ptr[in_page];
		if (slot.item_code == STOCK_EMPTY_KEY)
			return false;

		if (slot.item_code == order.item_code)
		{
			if (slot.free_qty < order.qty)
				return false;

			auto mut_slots = (StockSlot*)trx.get_mut_page(page_idx);
			mut_slots[in_page].free_qty -= order.qty;
			mut_slots[in_page].allocated_qty += order.qty;
			return true;
		}

		idx = (idx + 1) & mask;
	}

	return false;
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

	char const* db_path = "bench_wms.db";
	DeleteFileA(db_path);
	DeleteFileA("bench_wms.db.wal");

	auto db = Db::open(db_path, {
		.page_size = PAGE_SIZE,
		.enforce_commit_durability = ENFORCE_COMMIT_DURABILITY,
		.threads_count = 1,

		.initial_pages_capacity_reader = GRANULAR_TRX ? 4 : 256,
		.initial_pages_capacity_writer = GRANULAR_TRX ? 4 : 256,
		.initial_roots_pool_capacity = 5,
	}).value();
	DEFER_close(db);

	std::vector<StockSlot> rehash_scratch;

	// Benchmark 1: Import stocks
	auto t1_start = std::chrono::steady_clock::now();
	if (GRANULAR_TRX)
	{
		for (uint64_t i = 0; i < stocks.size(); i++)
		{
			auto trx = db.trx_w(0);
			DEFER_close(trx);
			insert_stock(trx, stocks[i].item_code, stocks[i].qty, rehash_scratch);
		}
	}
	else
	{
		auto trx = db.trx_w(0);
		DEFER_close(trx);
		for (uint64_t i = 0; i < stocks.size(); i++)
			insert_stock(trx, stocks[i].item_code, stocks[i].qty, rehash_scratch);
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
		if (trx.pages_count() > 0 && !trx.preload_mut_pages(0, trx.pages_count()))
			return 1;
		for (uint64_t i = 0; i < orders.size(); i++)
		{
			if (!allocate_order(trx, orders[i]))
				rejected_orders.push_back(orders[i]);
		}
	}
	auto t2_end = std::chrono::steady_clock::now();

	// Dump full stocks table and rejected orders
	std::vector<StockSlot> all_stocks;
	{
		auto trx = db.trx_r(0);
		DEFER_close(trx);
		if (trx.pages_count() > 0)
		{
			if (!trx.preload_pages(0, trx.pages_count()))
				return 1;

			auto hdr = (DbHeader const*)trx.get_page(0);
			uint64_t slot_pages = hdr->slots_capacity / SLOTS_PER_PAGE;
			all_stocks.reserve(hdr->items_count);

			for (uint64_t p = 1; p <= slot_pages; p++)
			{
				auto page_slots = (StockSlot const*)trx.get_page(p);
				for (uint64_t j = 0; j < SLOTS_PER_PAGE; j++)
				{
					if (page_slots[j].item_code != STOCK_EMPTY_KEY)
						all_stocks.push_back(page_slots[j]);
				}
			}
		}
	}

	std::sort(all_stocks.begin(), all_stocks.end(), [](StockSlot const& a, StockSlot const& b)
	{
		return a.item_code < b.item_code;
	});

	std::cout << "[Stocks]\n";
	for (uint64_t i = 0; i < all_stocks.size(); i++)
	{
		std::cout << all_stocks[i].item_code << ' '
			<< all_stocks[i].free_qty << ' '
			<< all_stocks[i].allocated_qty << '\n';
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