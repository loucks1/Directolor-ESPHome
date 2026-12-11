#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

unsigned long millis();

namespace esphome {
class Component {
public:
    virtual ~Component() = default;
    virtual void setup() {}
    virtual void loop() {}
    virtual void dump_config() {}

    void disable_loop() { this->loop_disabled_ = true; }
    void enable_loop() { this->loop_disabled_ = false; }
    void enable_loop_soon_any_context() { this->enable_soon_ = true; }
    bool is_disabled_loop() const { return this->loop_disabled_; }

    template <typename Func>
    void set_timeout(const char *name, uint32_t timeout, Func &&func)
    {
        this->cancel_timeout(name);
        this->timeouts_.push_back(Timeout{name, millis() + timeout, std::function<void()>(std::forward<Func>(func))});
    }
    void cancel_timeout(const char *name)
    {
        for (size_t i = this->timeouts_.size(); i > 0; i--)
        {
            if (this->timeouts_[i - 1].name == name)
                this->timeouts_.erase(this->timeouts_.begin() + static_cast<std::ptrdiff_t>(i - 1));
        }
    }

    // Host tests advance millis() and then run callbacks that are due.
    void fire_due_timeouts()
    {
        bool fired = true;
        while (fired)
        {
            fired = false;
            for (size_t i = 0; i < this->timeouts_.size(); i++)
            {
                if (millis() < this->timeouts_[i].due)
                    continue;
                std::function<void()> fn = this->timeouts_[i].fn;
                this->timeouts_.erase(this->timeouts_.begin() + static_cast<std::ptrdiff_t>(i));
                fn();
                fired = true;
                break;
            }
        }
    }

    bool loop_disabled_{false};
    bool enable_soon_{false};

private:
    struct Timeout
    {
        std::string name;
        unsigned long due;
        std::function<void()> fn;
    };
    std::vector<Timeout> timeouts_;
};
} // namespace esphome
