#include "..\megazine_engine.hpp"

Db open_db()
{
	return Db::open("bench3.db", { .page_size = 4096 * 16, . });
}