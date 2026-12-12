#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>

namespace FramePump
{
    using Clock = std::chrono::steady_clock;

    // F4SE 0.7.9, f4se/PluginAPI.h, F4SETaskInterface v2. The pinned
    // CommonLibF4RD wrapper exposes only the first two registration calls.
    struct TasksV2
    {
        std::uint32_t version;
        void (F4SEAPI* add)(F4SE::ITaskDelegate*);
        void (F4SEAPI* addUI)(F4SE::ITaskDelegate*);
        void (F4SEAPI* addPermanent)(F4SE::ITaskDelegate*);
    };

    template <void (*Tick)()>
    class Delegate final : public F4SE::ITaskDelegate
    {
    public:
        void Run() override
        {
            try {
                Tick();
                const auto now = Clock::now();
                if (now >= _flush) {
                    _flush = now + std::chrono::seconds(3);
                    spdlog::default_logger()->flush();
                }
            } catch (const std::exception& e) {
                spdlog::error("Main-thread queue: {}", e.what());
            } catch (...) {
                spdlog::error("Main-thread queue failed.");
            }
        }

    private:
        Clock::time_point _flush{};
    };

    using Register = decltype(TasksV2::addPermanent);

    inline Register GetRegistrar(const F4SE::LoadInterface* f4se)
    {
        auto* raw = f4se->QueryInterface(F4SE::LoadInterface::kTask);
        std::uint32_t version = 0;
        if (raw) {
            std::memcpy(&version, raw, sizeof(version));
        }
        if (version != 2) {
            spdlog::critical("F4SE task interface v2 required, found {}.", version);
            return nullptr;
        }
        TasksV2 tasks{};
        std::memcpy(&tasks, raw, sizeof(tasks));
        if (!tasks.addPermanent) {
            spdlog::critical("F4SE recurring tasks unavailable.");
            return nullptr;
        }
        return tasks.addPermanent;
    }

    template <void (*Tick)()>
    void Install(Register registrar)
    {
        // Permanent tasks run once per task pump. Ordinary AddTask callbacks
        // can drain recursively within the current pump, defeating a budget.
        static Delegate<Tick> delegate;
        registrar(&delegate);
    }
}
