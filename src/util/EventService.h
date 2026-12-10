#pragma once

#include "util/helpers/Singleton.h"

#include <functional>
#include <memory>
#include <vector>

enum class Events : int32_t
{
	ControllerChanged,
};

using ControllerChangedFunc = void(void);

// Lightweight replacement for the boost::signals2 signal that was used here.
class EventService : public Singleton<EventService>
{
	friend class Singleton<EventService>;
	EventService() = default;

public:
	using Connection = std::shared_ptr<std::function<void()>>;

	template <Events event, typename TFunc, typename TClass>
	Connection connect(TFunc function, TClass thisptr)
	{
		if constexpr (event == Events::ControllerChanged)
		{
			Connection slot = std::make_shared<std::function<void()>>([function, thisptr]() { (thisptr->*function)(); });
			m_controller_changed_handlers.emplace_back(slot);
			return slot;
		}
		else
		{
			cemu_assert_suspicious();
			return {};
		}
	}

	template <Events event>
	void disconnect(const Connection& slot)
	{
		if constexpr (event == Events::ControllerChanged)
		{
			for (auto it = m_controller_changed_handlers.begin(); it != m_controller_changed_handlers.end(); ++it)
			{
				if (*it == slot)
				{
					m_controller_changed_handlers.erase(it);
					return;
				}
			}
		}
		else
		{
			cemu_assert_suspicious();
		}
	}

	template <Events event, typename... TArgs>
	void signal(TArgs&&... args)
	{
		try
		{
			if constexpr (event == Events::ControllerChanged)
			{
				// Iterate over copies so handlers may disconnect themselves safely.
				auto handlers = m_controller_changed_handlers;
				for (const auto& handler : handlers)
					(*handler)(std::forward<TArgs>(args)...);
			}
			else
			{
				cemu_assert_suspicious();
			}
		}
		catch (const std::exception& ex)
		{
			cemuLog_log(LogType::Force, "error when signaling {}: {}", event, ex.what());
		}
	}

private:
	std::vector<Connection> m_controller_changed_handlers;
};
