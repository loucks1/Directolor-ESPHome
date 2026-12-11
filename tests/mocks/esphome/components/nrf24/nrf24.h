#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

// Defined by the unit-test harness. write_fast can advance it so a burst yields.
extern unsigned long current_millis;

namespace esphome {
namespace nrf24 {
    class NRF24Component {
    public:
        void add_on_data_callback(std::function<void(const uint8_t*, uint8_t)> cb) { callback_ = cb; }
        void set_auto_ack(bool) {}
        void set_crc_length(uint8_t) {}
        void stop_listening() {
            listening_ = false;
            ops_.push_back("stop_listening");
        }
        void start_listening() {
            listening_ = true;
            ops_.push_back("start_listening");
        }
        void power_down() { powered_ = false; power_down_count_++; }
        void power_up() { powered_ = true; power_up_count_++; }
        bool is_chip_connected() { chip_connected_reads_++; return chip_connected_; }
        bool is_ready() const { return ready_; }
        void set_tx_pipelining(bool enabled) {
            tx_pipelining_ = enabled;
            set_tx_pipelining_count_++;
        }
        bool tx_pipelining() const { return tx_pipelining_; }
        void enable_dynamic_ack() { enable_dynamic_ack_count_++; }
        void toggle_all_pipes(bool enabled) {
            ops_.push_back(enabled ? "toggle_all_pipes_on" : "toggle_all_pipes_off");
            pipes_open_ = enabled;
        }
        void set_address_width(uint8_t w) { address_width_ = w; }
        void open_reading_pipe(uint8_t pipe, uint64_t) {
            last_reading_pipe_ = pipe;
            ops_.push_back("open_reading_pipe");
        }
        void open_reading_pipe(uint8_t pipe, const uint8_t*) {
            last_reading_pipe_ = pipe;
            ops_.push_back("open_reading_pipe");
        }
        void open_writing_pipe(uint64_t) { writing_ = true; }
        void open_writing_pipe(const uint8_t *address)
        {
            writing_ = true;
            ops_.push_back("open_writing_pipe");
            if (address != nullptr)
            {
                std::memcpy(last_tx_addr_, address, sizeof(last_tx_addr_));
                tx_addr_set_ = true;
            }
        }
        void dump_config() {}
        void disable_loop() { loop_disabled_ = true; }
        void setup() { setup_count_++; }
        bool available()
        {
            available_calls_++;
            return false;
        }
        void read(void *buf, uint8_t len)
        {
            (void)buf;
            (void)len;
            read_calls_++;
        }
        bool tx_standby() {
            standby_count_++;
            return !fail_standby_;
        }
        bool write_fast(const uint8_t *data, uint8_t len, bool)
        {
            write_count_++;
            last_written_len_ = len > sizeof(last_written_) ? static_cast<uint8_t>(sizeof(last_written_)) : len;
            if (data != nullptr && last_written_len_ > 0)
                std::memcpy(last_written_, data, last_written_len_);
            if (advance_millis_on_write_ > 0)
                current_millis += static_cast<unsigned long>(advance_millis_on_write_);
            if (fail_writes_remaining_ > 0)
            {
                fail_writes_remaining_--;
                return false;
            }
            return true;
        }
        uint8_t get_payload_size() { return 32; }

        void trigger_incoming(const uint8_t* data, uint8_t len) {
            if (callback_) callback_(data, len);
        }

        int write_count_ = 0;
        int setup_count_ = 0;
        int available_calls_ = 0;
        int read_calls_ = 0;
        bool loop_disabled_ = false;
        int standby_count_ = 0;
        int power_down_count_ = 0;
        int power_up_count_ = 0;
        int chip_connected_reads_ = 0;
        int set_tx_pipelining_count_ = 0;
        int enable_dynamic_ack_count_ = 0;
        int fail_writes_remaining_ = 0;
        bool listening_ = false;
        bool powered_ = true;
        bool writing_ = false;
        bool tx_addr_set_ = false;
        bool ready_ = true;
        bool chip_connected_ = true;
        bool tx_pipelining_ = false;
        bool fail_standby_ = false;
        bool pipes_open_ = true;
        uint8_t last_reading_pipe_ = 0xFF;
        uint8_t last_tx_addr_[5]{};
        uint8_t address_width_ = 5;
        uint8_t last_written_[32]{};
        uint8_t last_written_len_{0};
        int advance_millis_on_write_{0};
        std::vector<std::string> ops_;

    private:
        std::function<void(const uint8_t*, uint8_t)> callback_;
    };
}
}

namespace nRF24L01 {
    constexpr uint8_t RF24_CRC_DISABLED = 0;
}
