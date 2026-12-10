#include "..\megazine_engine.hpp"
#include 

int main()
{
	auto db = Db::open("", { .page_size = PAGE_SIZE });
	return 0;
}