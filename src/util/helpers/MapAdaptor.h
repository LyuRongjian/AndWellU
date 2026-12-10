#pragma once

// https://ideone.com/k0H8Ei

#include <ranges>
#include <utility>

template <typename T, typename F>
struct map_adaptor
{
	using View = decltype(std::declval<const T&>() | std::views::transform(std::declval<F>()));

	map_adaptor(const T& t, const F& f) : _view(t | std::views::transform(f)) {}
	map_adaptor(map_adaptor& a) = delete;
	map_adaptor(map_adaptor&& a) = default;

	[[nodiscard]] auto begin() { return _view.begin(); }
	[[nodiscard]] auto end() { return _view.end(); }

	[[nodiscard]] auto begin() const { return _view.begin(); }
	[[nodiscard]] auto end() const { return _view.end(); }

	[[nodiscard]] auto cbegin() const { return _view.begin(); }
	[[nodiscard]] auto cend() const { return _view.end(); }

protected:
	View _view;
	F _f = {};
};

template <typename T, typename F>
auto get_map_adaptor(const T& t, const F& f) { return map_adaptor<T, F>(t, f); }

template <typename T>
auto get_keys(const T& t) { return get_map_adaptor(t, [](const auto& p) { return p.first; }); }

template <typename T>
auto get_values(const T& t) { return get_map_adaptor(t, [](const auto& p) { return p.second; }); }
