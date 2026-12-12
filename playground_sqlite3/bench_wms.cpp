#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <vector>
#include <sqlite3.h>

constexpr bool GRANULAR_TRX = false;
constexpr bool ENFORCE_COMMIT_DURABILITY = false;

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

void exec_sql(sqlite3* db, char const* sql)
{
	char* err = nullptr;
	if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK)
	{
		std::cerr << "SQLite error: " << (err ? err : "unknown") << '\n';
		sqlite3_free(err);
		std::exit(1);
	}
}

int main()
{
	std::ios::sync_with_stdio(false);

	auto stocks = load_binary_vec<InputStock>("stocks.bin");
	auto orders = load_binary_vec<InputOrder>("orders.bin");

	char const* db_path = "bench2_sqlite.db";
	std::remove(db_path);
	std::remove("bench2_sqlite.db-wal");
	std::remove("bench2_sqlite.db-shm");

	sqlite3* db = nullptr;
	if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK)
	{
		std::cerr << "Failed to open sqlite db\n";
		return 1;
	}

	exec_sql(db, "PRAGMA journal_mode = WAL;");
	exec_sql(db, ENFORCE_COMMIT_DURABILITY ? "PRAGMA synchronous = FULL;" : "PRAGMA synchronous = NORMAL;");
	exec_sql(db, "PRAGMA temp_store = MEMORY;");
	exec_sql(db, "PRAGMA cache_size = -65536;");
	exec_sql(db, "CREATE TABLE stocks (item_code INTEGER PRIMARY KEY, free_qty INTEGER NOT NULL, allocated_qty INTEGER NOT NULL);");

	// Benchmark 1: Import stocks
	auto t1_start = std::chrono::steady_clock::now();
	{
		sqlite3_stmt* stmt_ins = nullptr;
		sqlite3_prepare_v2(db, "INSERT INTO stocks (item_code, free_qty, allocated_qty) VALUES (?1, ?2, 0);", -1, &stmt_ins, nullptr);

		if (!GRANULAR_TRX)
			exec_sql(db, "BEGIN IMMEDIATE;");

		for (size_t i = 0; i < stocks.size(); i++)
		{
			sqlite3_bind_int64(stmt_ins, 1, (sqlite3_int64)stocks[i].item_code);
			sqlite3_bind_int64(stmt_ins, 2, (sqlite3_int64)stocks[i].qty);
			if (sqlite3_step(stmt_ins) != SQLITE_DONE)
			{
				std::cerr << "Insert failed\n";
				return 1;
			}
			sqlite3_reset(stmt_ins);
		}

		if (!GRANULAR_TRX)
			exec_sql(db, "COMMIT;");

		sqlite3_finalize(stmt_ins);
	}
	auto t1_end = std::chrono::steady_clock::now();

	// Benchmark 2: Alloc orders
	std::vector<InputOrder> rejected_orders;
	auto t2_start = std::chrono::steady_clock::now();
	{
		sqlite3_stmt* stmt_upd = nullptr;
		sqlite3_prepare_v2(
			db,
			"UPDATE stocks SET free_qty = free_qty - ?1, allocated_qty = allocated_qty + ?1 WHERE item_code = ?2 AND free_qty >= ?1;",
			-1,
			&stmt_upd,
			nullptr
		);

		if (!GRANULAR_TRX)
			exec_sql(db, "BEGIN IMMEDIATE;");

		for (size_t i = 0; i < orders.size(); i++)
		{
			sqlite3_bind_int64(stmt_upd, 1, (sqlite3_int64)orders[i].qty);
			sqlite3_bind_int64(stmt_upd, 2, (sqlite3_int64)orders[i].item_code);
			if (sqlite3_step(stmt_upd) != SQLITE_DONE)
			{
				std::cerr << "Update failed\n";
				return 1;
			}

			if (sqlite3_changes(db) == 0)
				rejected_orders.push_back(orders[i]);

			sqlite3_reset(stmt_upd);
		}

		if (!GRANULAR_TRX)
			exec_sql(db, "COMMIT;");

		sqlite3_finalize(stmt_upd);
	}
	auto t2_end = std::chrono::steady_clock::now();

	// Dump full stocks table and rejected orders
	std::cout << "[Stocks]\n";
	{
		sqlite3_stmt* stmt_sel = nullptr;
		sqlite3_prepare_v2(db, "SELECT item_code, free_qty, allocated_qty FROM stocks ORDER BY item_code;", -1, &stmt_sel, nullptr);
		while (sqlite3_step(stmt_sel) == SQLITE_ROW)
		{
			uint64_t item_code = (uint64_t)sqlite3_column_int64(stmt_sel, 0);
			uint32_t free_qty = (uint32_t)sqlite3_column_int64(stmt_sel, 1);
			uint32_t allocated_qty = (uint32_t)sqlite3_column_int64(stmt_sel, 2);
			std::cout << item_code << ' ' << free_qty << ' ' << allocated_qty << '\n';
		}
		sqlite3_finalize(stmt_sel);
	}

	std::cout << "[Rejected orders]\n";
	for (size_t i = 0; i < rejected_orders.size(); i++)
	{
		std::cout << rejected_orders[i].order_code << ' '
			<< rejected_orders[i].item_code << ' '
			<< rejected_orders[i].qty << '\n';
	}

	sqlite3_close(db);

	double import_ms = std::chrono::duration<double, std::milli>(t1_end - t1_start).count();
	double alloc_ms = std::chrono::duration<double, std::milli>(t2_end - t2_start).count();
	std::cout << "Import stocks: " << import_ms << " ms\n";
	std::cout << "Alloc orders:  " << alloc_ms << " ms\n";

	return 0;
}