#include "Cafe/HW/Latte/Core/WyAttribSnapshot.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <thread>
#include <vector>

int main()
{
	using namespace WyAttribSnapshot;
	std::vector<uint8_t> bytes(PageSize + 1, 0x31);
	auto first = Capture({}, bytes.data(), bytes.size());
	auto identical = Capture(first, bytes.data(), bytes.size());
	assert(first == identical);

	bytes.back() = 0x72;
	auto second = Capture(first, bytes.data(), bytes.size());
	assert(first != second);
	assert(first->page(0) == second->page(0));
	assert(first->page(1) != second->page(1));
	assert(first->page(1)->bytes[0] == 0x31);
	assert(second->page(1)->bytes[0] == 0x72);
	assert(second->size == PageSize + 1);

	auto shortened = Capture(second, bytes.data(), PageSize);
	assert(shortened->size == PageSize && shortened->pageCount() == 1);
	assert(first->page(1)->bytes[0] == 0x31);

	std::thread producer([&] {
		auto current = second;
		for (unsigned i = 0; i < 1000; ++i)
		{
			std::fill(bytes.begin(), bytes.end(), static_cast<uint8_t>(i));
			current = Capture(current, bytes.data(), bytes.size());
		}
	});
	for (unsigned i = 0; i < 1000; ++i)
	{
		assert(first->page(0)->bytes[0] == 0x31);
		assert(first->page(1)->bytes[0] == 0x31);
	}
	producer.join();
}
