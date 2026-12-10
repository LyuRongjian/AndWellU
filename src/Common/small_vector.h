#pragma once

// Minimal replacements for container::small_vector / static_vector,
// covering the API surface used by the engine (push_back, emplace_back,
// erase, insert, resize, clear, indexing, iteration).

#include <cassert>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace container
{
namespace detail
{
template <typename T>
class SmallVectorStorage
{
  public:
	SmallVectorStorage()
	{
		set_inline();
	}

	~SmallVectorStorage()
	{
		if (!is_inline())
			::operator delete(m_ptr);
	}

	[[nodiscard]] bool is_inline() const { return m_ptr == inline_ptr(); }

	[[nodiscard]] T* data() { return m_ptr; }
	[[nodiscard]] const T* data() const { return m_ptr; }

	void swap_heap_ptr(SmallVectorStorage& other) noexcept
	{
		std::swap(m_ptr, other.m_ptr);
	}

  protected:
	T* inline_ptr() { return reinterpret_cast<T*>(m_inline); }
	const T* inline_ptr() const { return reinterpret_cast<const T*>(m_inline); }

	void set_inline() { m_ptr = inline_ptr(); }

	void allocate_heap(size_t capacity)
	{
		m_ptr = static_cast<T*>(::operator new(capacity * sizeof(T), std::align_val_t(alignof(T))));
	}

	void deallocate_heap(T* ptr, size_t capacity)
	{
		::operator delete(ptr, std::align_val_t(alignof(T)));
	}

  private:
	T* m_ptr;
	alignas(alignof(T)) std::byte m_inline[1]; // actual size provided by derived class
};
} // namespace detail

template <typename T>
class SmallVectorBase
{
};

// Fixed inline capacity with heap fallback, mirroring
// container::small_vector<T, N>.
template <typename T, size_t N>
class small_vector
{
  public:
	using value_type = T;
	using size_type = size_t;
	using iterator = T*;
	using const_iterator = const T*;

	small_vector() { init(); }

	small_vector(std::initializer_list<T> init)
	{
		init();
		reserve(init.size());
		for (const T& v : init)
			emplace_back(v);
	}

	small_vector(const small_vector& other)
	{
		init();
		assign_from(other.begin(), other.end());
	}

	small_vector(small_vector&& other) noexcept
	{
		init();
		if (other.is_inline())
		{
			move_from_inline(other);
		}
		else
		{
			m_data = other.m_data;
			m_size = other.m_size;
			m_capacity = other.m_capacity;
			other.init();
		}
	}

	small_vector& operator=(const small_vector& other)
	{
		if (this != &other)
		{
			clear();
			reserve(other.m_size);
			assign_from(other.begin(), other.end());
		}
		return *this;
	}

	small_vector& operator=(small_vector&& other) noexcept
	{
		if (this != &other)
		{
			clear();
			if (is_inline() && other.is_inline())
			{
				move_from_inline(other);
			}
			else
			{
				deallocate();
				if (other.is_inline())
				{
					init();
					move_from_inline(other);
				}
				else
				{
					m_data = other.m_data;
					m_size = other.m_size;
					m_capacity = other.m_capacity;
					other.init();
				}
			}
		}
		return *this;
	}

	~small_vector() { clear(); }

	[[nodiscard]] T* data() { return m_data; }
	[[nodiscard]] const T* data() const { return m_data; }
	[[nodiscard]] size_t size() const { return m_size; }
	[[nodiscard]] bool empty() const { return m_size == 0; }
	[[nodiscard]] size_t capacity() const { return m_capacity; }

	iterator begin() { return m_data; }
	iterator end() { return m_data + m_size; }
	const_iterator begin() const { return m_data; }
	const_iterator end() const { return m_data + m_size; }
	const_iterator cbegin() const { return m_data; }
	const_iterator cend() const { return m_data + m_size; }

	T& operator[](size_t index)
	{
		assert(index < m_size);
		return m_data[index];
	}
	const T& operator[](size_t index) const
	{
		assert(index < m_size);
		return m_data[index];
	}

	T& front()
	{
		assert(m_size > 0);
		return m_data[0];
	}
	const T& front() const
	{
		assert(m_size > 0);
		return m_data[0];
	}
	T& back()
	{
		assert(m_size > 0);
		return m_data[m_size - 1];
	}
	const T& back() const
	{
		assert(m_size > 0);
		return m_data[m_size - 1];
	}

	void push_back(const T& value) { emplace_back(value); }
	void push_back(T&& value) { emplace_back(std::move(value)); }

	template <typename... TArgs>
	T& emplace_back(TArgs&&... args)
	{
		if (m_size == m_capacity)
			grow();
		T* slot = m_data + m_size;
		std::construct_at(slot, std::forward<TArgs>(args)...);
		++m_size;
		return *slot;
	}

	void pop_back()
	{
		assert(m_size > 0);
		std::destroy_at(m_data + m_size - 1);
		--m_size;
	}

	void clear()
	{
		std::destroy_n(m_data, m_size);
		m_size = 0;
	}

	void reserve(size_t newCapacity)
	{
		if (newCapacity > m_capacity)
			reallocate(newCapacity);
	}

	void resize(size_t newSize)
	{
		if (newSize < m_size)
		{
			std::destroy_n(m_data + newSize, m_size - newSize);
			m_size = newSize;
			return;
		}
		if (newSize > m_size)
		{
			reserve(newSize);
			while (m_size < newSize)
				emplace_back();
		}
	}

	iterator erase(const_iterator pos)
	{
		assert(pos >= begin() && pos < end());
		T* ptr = m_data + (pos - begin());
		std::move(ptr + 1, m_data + m_size, ptr);
		std::destroy_at(m_data + m_size - 1);
		--m_size;
		return ptr;
	}

	iterator insert(const_iterator pos, const T& value)
	{
		size_t offset = pos - begin();
		emplace_back(value);
		std::rotate(begin() + offset, end() - 1, end());
		return begin() + offset;
	}

	template <typename Iter>
	iterator insert(const_iterator pos, Iter first, Iter last)
	{
		size_t offset = pos - begin();
		size_t count = last - first;
		reserve(m_size + count);
		for (size_t i = 0; i < count; ++i)
			std::construct_at(m_data + m_size + i, std::move_if_noexcept(m_data[offset + i]));
		m_size += count;
		for (size_t i = 0; i < count; ++i, ++first)
			m_data[offset + i] = *first;
		return begin() + offset;
	}

	void swap(small_vector& other) noexcept
	{
		if (is_inline() && other.is_inline())
		{
			small_vector tmp(std::move(other));
			other = std::move(*this);
			*this = std::move(tmp);
		}
		else
		{
			std::swap(m_data, other.m_data);
			std::swap(m_size, other.m_size);
			std::swap(m_capacity, other.m_capacity);
		}
	}

  private:
	alignas(alignof(T)) std::byte m_inline[sizeof(T) * N];
	T* m_data;
	size_t m_size = 0;
	size_t m_capacity = N;

	bool is_inline() const { return m_data == reinterpret_cast<const T*>(m_inline); }

	void init()
	{
		m_data = reinterpret_cast<T*>(m_inline);
		m_size = 0;
		m_capacity = N;
	}

	void move_from_inline(small_vector& other) noexcept
	{
		for (size_t i = 0; i < other.m_size; ++i)
			std::construct_at(m_data + i, std::move(other.m_data[i]));
		m_size = other.m_size;
		other.clear();
	}

	void deallocate()
	{
		if (!is_inline())
			::operator delete(m_data, std::align_val_t(alignof(T)));
	}

	void grow()
	{
		reallocate(m_capacity == 0 ? 8 : m_capacity * 2);
	}

	void reallocate(size_t newCapacity)
	{
		T* newPtr = static_cast<T*>(::operator new(newCapacity * sizeof(T), std::align_val_t(alignof(T))));
		for (size_t i = 0; i < m_size; ++i)
			std::construct_at(newPtr + i, std::move_if_noexcept(m_data[i]));
		std::destroy_n(m_data, m_size);
		deallocate();
		m_data = newPtr;
		m_capacity = newCapacity;
	}

	template <typename Iter>
	void assign_from(Iter first, Iter last)
	{
		for (; first != last; ++first)
			emplace_back(*first);
	}
};

// Fixed-capacity vector without heap fallback, mirroring
// container::static_vector<T, N>.
template <typename T, size_t N>
class static_vector
{
  public:
	using value_type = T;
	using size_type = size_t;
	using iterator = T*;
	using const_iterator = const T*;

	static_vector() = default;

	static_vector(size_t count)
	{
		assert(count <= N);
		while (m_size < count)
			emplace_back();
	}

	static_vector(std::initializer_list<T> init)
	{
		assert(init.size() <= N);
		for (const T& v : init)
			emplace_back(v);
	}

	static_vector(const static_vector& other)
	{
		for (const T& v : other)
			emplace_back(v);
	}

	static_vector(static_vector&& other)
	{
		for (T& v : other)
			emplace_back(std::move(v));
		other.clear();
	}

	static_vector& operator=(const static_vector& other)
	{
		if (this != &other)
		{
			clear();
			for (const T& v : other)
				emplace_back(v);
		}
		return *this;
	}

	static_vector& operator=(static_vector&& other)
	{
		if (this != &other)
		{
			clear();
			for (T& v : other)
				emplace_back(std::move(v));
			other.clear();
		}
		return *this;
	}

	~static_vector() { clear(); }

	[[nodiscard]] T* data() { return reinterpret_cast<T*>(m_inline); }
	[[nodiscard]] const T* data() const { return reinterpret_cast<const T*>(m_inline); }
	[[nodiscard]] size_t size() const { return m_size; }
	[[nodiscard]] static constexpr size_t capacity() { return N; }
	[[nodiscard]] bool empty() const { return m_size == 0; }

	iterator begin() { return data(); }
	iterator end() { return data() + m_size; }
	const_iterator begin() const { return data(); }
	const_iterator end() const { return data() + m_size; }
	const_iterator cbegin() const { return data(); }
	const_iterator cend() const { return data() + m_size; }

	T& operator[](size_t index)
	{
		assert(index < m_size);
		return data()[index];
	}
	const T& operator[](size_t index) const
	{
		assert(index < m_size);
		return data()[index];
	}

	T& front()
	{
		assert(m_size > 0);
		return data()[0];
	}
	const T& front() const
	{
		assert(m_size > 0);
		return data()[0];
	}
	T& back()
	{
		assert(m_size > 0);
		return data()[m_size - 1];
	}
	const T& back() const
	{
		assert(m_size > 0);
		return data()[m_size - 1];
	}

	void push_back(const T& value) { emplace_back(value); }
	void push_back(T&& value) { emplace_back(std::move(value)); }

	template <typename... TArgs>
	T& emplace_back(TArgs&&... args)
	{
		assert(m_size < N);
		T* slot = data() + m_size;
		std::construct_at(slot, std::forward<TArgs>(args)...);
		++m_size;
		return *slot;
	}

	void pop_back()
	{
		assert(m_size > 0);
		std::destroy_at(data() + m_size - 1);
		--m_size;
	}

	void clear() { std::destroy_n(data(), m_size); m_size = 0; }

	void resize(size_t newSize)
	{
		assert(newSize <= N);
		if (newSize < m_size)
		{
			std::destroy_n(data() + newSize, m_size - newSize);
			m_size = newSize;
			return;
		}
		while (m_size < newSize)
			emplace_back();
	}

	iterator erase(const_iterator pos)
	{
		assert(pos >= begin() && pos < end());
		T* ptr = data() + (pos - begin());
		std::move(ptr + 1, data() + m_size, ptr);
		std::destroy_at(data() + m_size - 1);
		--m_size;
		return ptr;
	}

	iterator insert(const_iterator pos, const T& value)
	{
		size_t offset = pos - begin();
		emplace_back(value);
		std::rotate(begin() + offset, end() - 1, end());
		return begin() + offset;
	}

	template <typename Iter>
	iterator insert(const_iterator pos, Iter first, Iter last)
	{
		assert(last >= first);
		size_t offset = pos - begin();
		size_t count = static_cast<size_t>(last - first);
		assert(m_size + count <= N);
		for (size_t i = 0; i < count; ++i)
			std::construct_at(data() + m_size + i, std::move_if_noexcept(data()[offset + i]));
		m_size += count;
		for (size_t i = 0; i < count; ++i, ++first)
			data()[offset + i] = *first;
		return begin() + offset;
	}

  private:
	alignas(alignof(T)) std::byte m_inline[sizeof(T) * N];
	size_t m_size = 0;
};
} // namespace container
