#include <iostream>
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <iomanip>
#include <initializer_list>
#include <vector>
#include "esphome.h"
#include "esphome/components/nrf24/nrf24.h"
#include "../../components/directolor_radio/directolor_radio.h"
#include "../../components/directolor_radio/directolor_packet.h"
#include "../../components/directolor_radio/payload_queue.h"
#include "../../components/directolor_cover/directolor_cover.h"

// Mock millis global
unsigned long current_millis = 0;
unsigned long millis() {
    return current_millis;
}

using namespace esphome::directolor_radio;
using namespace esphome::nrf24;

static int tests_run = 0;
static int tests_failed = 0;

#define EXPECT_TRUE(cond) do { \
    tests_run++; \
    if (!(cond)) { \
        tests_failed++; \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " " << #cond << std::endl; \
    } \
} while (0)

#define EXPECT_EQ(a, b) do { \
    tests_run++; \
    auto _a = (a); auto _b = (b); \
    if (_a != _b) { \
        tests_failed++; \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ \
                  << " " << #a << " (" << (long long)_a << ") != " << #b \
                  << " (" << (long long)_b << ")" << std::endl; \
    } \
} while (0)

#define EXPECT_NEAR(a, b, eps) do { \
    tests_run++; \
    double _a = static_cast<double>(a); \
    double _b = static_cast<double>(b); \
    double _e = static_cast<double>(eps); \
    if (!(_a > _b - _e && _a < _b + _e)) { \
        tests_failed++; \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ \
                  << " " << #a << " (" << _a << ") near " << #b \
                  << " (" << _b << ")" << std::endl; \
    } \
} while (0)

static int find_op(const NRF24Component &radio, const char *name, int start = 0) {
    for (int i = start; i < static_cast<int>(radio.ops_.size()); i++) {
        if (radio.ops_[static_cast<size_t>(i)] == name)
            return i;
    }
    return -1;
}

void test_payload_queue() {
    PayloadQueue q;
    EXPECT_TRUE(q.isEmpty());
    EXPECT_EQ(q.size(), 0);

    PayloadEntry seed{};
    seed.logical = true;
    seed.send_attempts = 10;
    seed.payload[0] = 0xAB;

    EXPECT_TRUE(q.enqueue_entry(seed));
    EXPECT_EQ(q.size(), 1);
    EXPECT_TRUE(!q.isEmpty());

    PayloadEntry entry{};
    EXPECT_TRUE(q.dequeue(entry));
    EXPECT_EQ(entry.send_attempts, 10);
    EXPECT_EQ(entry.payload[0], 0xAB);
    EXPECT_TRUE(q.isEmpty());

    // Fill to capacity
    for (size_t i = 0; i < PayloadQueue::capacity(); i++) {
        seed.payload[0] = static_cast<uint8_t>(i);
        seed.send_attempts = static_cast<int>(i + 1);
        EXPECT_TRUE(q.enqueue_entry(seed));
    }
    EXPECT_TRUE(!q.enqueue_entry(seed)); // full
    EXPECT_EQ(q.size(), static_cast<int>(PayloadQueue::capacity()));

    // Drain and verify order
    for (size_t i = 0; i < PayloadQueue::capacity(); i++) {
        EXPECT_TRUE(q.dequeue(entry));
        EXPECT_EQ(entry.payload[0], static_cast<uint8_t>(i));
        EXPECT_EQ(entry.send_attempts, static_cast<int>(i + 1));
    }
    EXPECT_TRUE(q.isEmpty());
    EXPECT_TRUE(!q.dequeue(entry));

    // Removing a middle entry keeps the relative order of the others.
    for (uint8_t i = 1; i <= 3; i++) {
        seed.payload[0] = i;
        seed.send_attempts = i;
        EXPECT_TRUE(q.enqueue_entry(seed));
    }
    EXPECT_TRUE(q.remove_at(1));
    EXPECT_EQ(q.size(), 2);
    EXPECT_TRUE(q.dequeue(entry));
    EXPECT_EQ(entry.payload[0], 1);
    EXPECT_TRUE(q.dequeue(entry));
    EXPECT_EQ(entry.payload[0], 3);
    EXPECT_TRUE(q.isEmpty());

    std::cout << "test_payload_queue passed" << std::endl;
}

void test_payload_matching() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.setup();
    radio.set_listening(true);

    // Enter learning mode via loop
    radio.loop();
    EXPECT_TRUE(mock_nrf.listening_);
    EXPECT_EQ(mock_nrf.chip_connected_reads_, 1);
    const int search_stop = find_op(mock_nrf, "stop_listening");
    EXPECT_TRUE(search_stop >= 0);
    EXPECT_EQ(find_op(mock_nrf, "toggle_all_pipes_off", search_stop), search_stop + 1);
    const int search_open = find_op(mock_nrf, "open_reading_pipe", search_stop);
    EXPECT_TRUE(search_open > search_stop);
    EXPECT_TRUE(find_op(mock_nrf, "start_listening", search_open) > search_open);
    EXPECT_EQ(mock_nrf.last_reading_pipe_, 1);

    uint8_t fake_payload[32] = {0};
    fake_payload[0] = 0xAA;
    fake_payload[1] = 0xBB;
    fake_payload[2] = 0xC0;
    fake_payload[3] = 0x11;
    fake_payload[4] = 0x00;
    fake_payload[5] = 0x05;
    fake_payload[9] = 0xCC;
    fake_payload[10] = 0xDD;

    mock_nrf.trigger_incoming(fake_payload, 32);

    EXPECT_TRUE(radio.has_sniffed_code());
    auto code = radio.get_sniffed_remote_code();
    EXPECT_EQ(code[0], 0xAA);
    EXPECT_EQ(code[1], 0xBB);
    EXPECT_EQ(code[2], 0xCC);
    EXPECT_EQ(code[3], 0xDD);

    std::cout << "test_payload_matching passed" << std::endl;
}

void test_non_blocking_dense_send() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_message_send_repeats(30);
    radio.set_cooldown(0);
    radio.set_listening(false);
    radio.setup();

    // Skip learning branch
    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));
    EXPECT_EQ(radio.pending_payload_count(), 1);

    current_millis = 0;
    radio.loop(); // dequeue + power_up; wait Tpd2stby before TX
    EXPECT_EQ(mock_nrf.write_count_, 0);
    EXPECT_TRUE(mock_nrf.powered_);
    // send_code uses is_ready() and must not SPI-probe the chip each loop.
    EXPECT_EQ(mock_nrf.chip_connected_reads_, 0);
    EXPECT_EQ(mock_nrf.set_tx_pipelining_count_, 0);
    EXPECT_EQ(mock_nrf.enable_dynamic_ack_count_, 0);
    const int tx_stop = find_op(mock_nrf, "stop_listening");
    EXPECT_TRUE(tx_stop >= 0);
    EXPECT_EQ(find_op(mock_nrf, "toggle_all_pipes_off", tx_stop), tx_stop + 1);
    EXPECT_TRUE(find_op(mock_nrf, "open_writing_pipe", tx_stop) > tx_stop);
    // TX pipe must stay the pre-nrf24_espidf-PR#3 register image: 00 00 06 04 06.
    static const uint8_t expected_tx_addr[5] = {0x00, 0x00, 0x06, 0x04, 0x06};
    EXPECT_TRUE(mock_nrf.writing_);
    EXPECT_TRUE(mock_nrf.tx_addr_set_);
    EXPECT_EQ(mock_nrf.address_width_, 3);
    EXPECT_TRUE(std::memcmp(mock_nrf.last_tx_addr_, expected_tx_addr, sizeof(expected_tx_addr)) == 0);

    current_millis = TX_POWER_UP_SETTLE_MS;
    radio.loop();
    // The burst runs to completion in one worker slice. It does not return
    // to the main loop after TX_BURST_BUDGET_MS.
    EXPECT_EQ(mock_nrf.write_count_, 30);
    EXPECT_EQ(radio.pending_payload_count(), 0);
    EXPECT_TRUE(!mock_nrf.powered_);
    EXPECT_EQ(mock_nrf.power_down_count_, 1);

    // Second payload: verify multi-payload queue drain with cooldown=0.
    // Different radios stay separate entries.
    mock_nrf.write_count_ = 0;
    const uint8_t other_code[4] = {0x22, 0x22, 0x33, 0x33};
    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));
    EXPECT_TRUE(radio.submit_command(other_code, 1, directolor_open, 1));
    EXPECT_EQ(radio.pending_payload_count(), 2);

    radio.loop(); // power_up first remaining payload
    EXPECT_EQ(mock_nrf.write_count_, 0);
    current_millis += TX_POWER_UP_SETTLE_MS;
    radio.loop(); // finishes first
    EXPECT_EQ(mock_nrf.write_count_, 30);
    EXPECT_EQ(radio.pending_payload_count(), 1);
    EXPECT_TRUE(!mock_nrf.powered_);

    current_millis += 1;
    radio.loop(); // power_up second (cooldown 0: now - finish < 0 is false)
    EXPECT_EQ(mock_nrf.write_count_, 30);
    current_millis += TX_POWER_UP_SETTLE_MS;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 60);
    EXPECT_EQ(radio.pending_payload_count(), 0);
    EXPECT_TRUE(!mock_nrf.powered_);
    EXPECT_EQ(mock_nrf.chip_connected_reads_, 0);
    EXPECT_EQ(mock_nrf.enable_dynamic_ack_count_, 0);
    EXPECT_EQ(mock_nrf.set_tx_pipelining_count_, 0);

    std::cout << "test_non_blocking_dense_send passed" << std::endl;
}

void test_power_down_and_cooldown_between_payloads() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_message_send_repeats(10);
    radio.set_cooldown(100);
    radio.set_listening(false);
    radio.setup();

    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    const uint8_t other_code[4] = {0x22, 0x22, 0x33, 0x33};
    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));
    EXPECT_TRUE(radio.submit_command(other_code, 1, directolor_open, 1));

    current_millis = 1000;
    radio.loop(); // power_up
    EXPECT_EQ(mock_nrf.write_count_, 0);
    EXPECT_TRUE(mock_nrf.powered_);

    current_millis += TX_POWER_UP_SETTLE_MS;
    radio.loop(); // complete first payload and power down
    EXPECT_EQ(mock_nrf.write_count_, 10);
    EXPECT_EQ(radio.pending_payload_count(), 1);
    EXPECT_TRUE(!mock_nrf.powered_);
    EXPECT_EQ(mock_nrf.power_down_count_, 1);

    // Still inside 100 ms cooldown: must stay powered down and not TX
    current_millis += 99;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 10);
    EXPECT_TRUE(!mock_nrf.powered_);
    EXPECT_EQ(radio.pending_payload_count(), 1);

    current_millis += 1; // cooldown elapsed
    radio.loop(); // power_up second payload
    EXPECT_EQ(mock_nrf.write_count_, 10);
    EXPECT_TRUE(mock_nrf.powered_);
    EXPECT_EQ(mock_nrf.power_up_count_, 2);

    current_millis += TX_POWER_UP_SETTLE_MS - 1;
    radio.loop(); // still settling
    EXPECT_EQ(mock_nrf.write_count_, 10);

    current_millis += 1;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 20);
    EXPECT_EQ(radio.pending_payload_count(), 0);
    EXPECT_TRUE(!mock_nrf.powered_);
    EXPECT_EQ(mock_nrf.power_down_count_, 2);

    std::cout << "test_power_down_and_cooldown_between_payloads passed" << std::endl;
}

void test_queue_full_drop() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_message_send_repeats(1);
    radio.set_listening(false);
    radio.setup();

    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    for (size_t i = 0; i < PayloadQueue::capacity(); i++) {
        EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_join, 1));
    }
    EXPECT_TRUE(!radio.submit_command(radio_code, 1, directolor_join, 1));
    EXPECT_EQ(radio.pending_payload_count(), static_cast<int>(PayloadQueue::capacity()));

    std::cout << "test_queue_full_drop passed" << std::endl;
}

void test_burst_yields_when_time_advances() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_message_send_repeats(100);
    radio.set_cooldown(0);
    radio.set_listening(false);
    radio.setup();

    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));

    // write_fast advances millis, which used to exhaust TX_BURST_BUDGET_MS and
    // return to the main loop mid-burst. The worker now finishes the burst.
    mock_nrf.advance_millis_on_write_ = 10;
    current_millis = 1000;
    radio.loop(); // power_up; wait settle
    EXPECT_EQ(mock_nrf.write_count_, 0);
    current_millis += TX_POWER_UP_SETTLE_MS;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 100);
    EXPECT_TRUE(!mock_nrf.powered_);

    std::cout << "test_burst_yields_when_time_advances passed" << std::endl;
}

static void print_packet(const char *label, const uint8_t *data, size_t len) {
    std::cout << label << ":";
    const std::ios::fmtflags flags = std::cout.flags();
    for (size_t i = 0; i < len; i++) {
        std::cout << ' ' << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
                  << static_cast<int>(data[i]);
    }
    std::cout.flags(flags);
    std::cout << std::endl;
}

static void expect_channels(const PayloadEntry &entry, std::initializer_list<uint8_t> channels) {
    EXPECT_EQ(entry.channel_count, static_cast<int>(channels.size()));
    uint8_t index = 0;
    for (uint8_t channel : channels) {
        EXPECT_EQ(entry.channels[index], channel);
        index++;
    }
}

// Motion frames are right-aligned in the 32-byte buffer. These offsets fall out of
// the prototype: length byte at unpadded index 3, channels inserted at index 14,
// action fixed at on-air index 28 because padding shrinks as channels are added.
static void expect_motion_layout(const uint8_t *packet, const uint8_t radio[4],
                                 const uint8_t *channels, uint8_t channel_count, uint8_t action) {
    const int pad = 10 - static_cast<int>(channel_count);
    EXPECT_TRUE(pad >= 0);
    for (int i = 0; i < pad; i++)
        EXPECT_EQ(packet[i], 0x55);
    EXPECT_EQ(packet[pad + 0], radio[0]);
    EXPECT_EQ(packet[pad + 1], radio[1]);
    EXPECT_EQ(packet[pad + 2], 0xC0);
    EXPECT_EQ(packet[pad + 3], static_cast<int>(0x10 + channel_count));
    EXPECT_EQ(packet[pad + 11], 0x86);
    for (uint8_t i = 0; i < channel_count; i++)
        EXPECT_EQ(packet[pad + 14 + i], channels[i]);
    EXPECT_EQ(packet[24], 0x00);
    EXPECT_EQ(packet[27], 0x52);
    EXPECT_EQ(packet[28], action);
}

static void transmit_one(DirectolorRadio &radio, NRF24Component &mock) {
    current_millis = 5000;
    radio.loop();
    current_millis = 5000 + TX_POWER_UP_SETTLE_MS;
    radio.loop();
}

void test_print_transmitted_packets() {
    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    struct Case {
        const char *label;
        uint8_t channels[6];
        uint8_t count;
    };
    const Case cases[] = {
        {"single-blind packet (1 channel)", {1}, 1},
        {"multi-blind packet (2 channels)", {1, 2}, 2},
        {"multi-blind packet (6 channels)", {1, 2, 3, 4, 5, 6}, 6},
    };

    for (const Case &packet_case : cases) {
        uint8_t rng = 0x3C;
        std::srand(1);
        uint8_t expected[32];
        EXPECT_EQ(build_on_air_payload(expected, radio_code, packet_case.channels, packet_case.count,
                                       directolor_open, rng),
                  32);
        expect_motion_layout(expected, radio_code, packet_case.channels, packet_case.count, directolor_open);

        DirectolorRadio radio;
        NRF24Component mock_nrf;
        radio.set_nrf24(&mock_nrf);
        radio.set_message_send_repeats(1);
        radio.set_cooldown(0);
        radio.set_listening(false);
        radio.setup();
        radio.set_command_random(0x3C);
        std::srand(1);
        for (uint8_t i = 0; i < packet_case.count; i++)
            EXPECT_TRUE(radio.submit_command(radio_code, packet_case.channels[i], directolor_open, 1));
        EXPECT_EQ(radio.pending_payload_count(), 1);

        transmit_one(radio, mock_nrf);
        EXPECT_EQ(mock_nrf.write_count_, 1);
        EXPECT_EQ(mock_nrf.last_written_len_, 32);
        const int same_bytes = std::memcmp(mock_nrf.last_written_, expected, 32);
        EXPECT_EQ(same_bytes, 0);
        print_packet(packet_case.label, mock_nrf.last_written_, mock_nrf.last_written_len_);
    }

    std::cout << "test_print_transmitted_packets passed" << std::endl;
}

void test_queue_merge() {
    const uint8_t radio_a[4] = {0x11, 0x11, 0x38, 0x28};
    const uint8_t radio_b[4] = {0x22, 0x33, 0x44, 0x55};

    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_message_send_repeats(4);
    radio.set_listening(false);
    radio.setup();

    // Channel 2 then a later open for channel 1 collapse in place. The close
    // queued for channel 1 is superseded by that newer open.
    EXPECT_TRUE(radio.submit_command(radio_a, 2, directolor_open, 3));
    EXPECT_TRUE(radio.submit_command(radio_a, 1, directolor_close, 3));
    EXPECT_TRUE(radio.submit_command(radio_a, 1, directolor_open, 3));
    EXPECT_EQ(radio.pending_payload_count(), 1);

    PayloadEntry entry{};
    EXPECT_TRUE(radio.copy_pending(0, entry));
    EXPECT_TRUE(entry.logical);
    EXPECT_TRUE(entry.mergeable);
    EXPECT_EQ(entry.action, directolor_open);
    EXPECT_EQ(entry.code_attempts_left, 3);
    expect_channels(entry, {1, 2});

    // Duplicate channel is not inserted again and does not create a request.
    EXPECT_TRUE(radio.submit_command(radio_a, 2, directolor_open, 3));
    EXPECT_EQ(radio.pending_payload_count(), 1);
    EXPECT_TRUE(radio.copy_pending(0, entry));
    expect_channels(entry, {1, 2});

    // A different radio with the same action stays its own request, at the tail.
    EXPECT_TRUE(radio.submit_command(radio_b, 1, directolor_open, 1));
    EXPECT_EQ(radio.pending_payload_count(), 2);
    EXPECT_TRUE(radio.copy_pending(1, entry));
    EXPECT_EQ(entry.radio_code[0], 0x22);
    EXPECT_EQ(entry.action, directolor_open);
    expect_channels(entry, {1});

    // Join frames are not multi-channel motion packets, so two joins stay separate.
    // Channels 8 and 9 are not in the queued open, so they do not supersede it.
    EXPECT_TRUE(radio.submit_command(radio_a, 8, directolor_join, 1));
    EXPECT_TRUE(radio.submit_command(radio_a, 9, directolor_join, 1));
    EXPECT_EQ(radio.pending_payload_count(), 4);
    EXPECT_TRUE(radio.copy_pending(2, entry));
    EXPECT_TRUE(!entry.mergeable);
    EXPECT_EQ(entry.action, directolor_join);
    expect_channels(entry, {8});
    EXPECT_TRUE(radio.copy_pending(3, entry));
    EXPECT_EQ(entry.action, directolor_join);
    expect_channels(entry, {9});

    std::cout << "test_queue_merge passed" << std::endl;
}

void test_queue_merge_channel_cap() {
    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_listening(false);
    radio.setup();

    for (uint8_t channel = 1; channel <= 6; channel++)
        EXPECT_TRUE(radio.submit_command(radio_code, channel, directolor_open, 1));
    EXPECT_EQ(radio.pending_payload_count(), 1);

    PayloadEntry entry{};
    EXPECT_TRUE(radio.copy_pending(0, entry));
    expect_channels(entry, {1, 2, 3, 4, 5, 6});

    // The 7th channel is kept as its own request, not dropped.
    EXPECT_TRUE(radio.submit_command(radio_code, 7, directolor_open, 1));
    EXPECT_EQ(radio.pending_payload_count(), 2);
    EXPECT_TRUE(radio.copy_pending(0, entry));
    expect_channels(entry, {1, 2, 3, 4, 5, 6});
    EXPECT_TRUE(radio.copy_pending(1, entry));
    expect_channels(entry, {7});

    // A further channel fills the overflow packet instead of opening a third one,
    // and does not reshuffle the already-full packet.
    EXPECT_TRUE(radio.submit_command(radio_code, 8, directolor_open, 1));
    EXPECT_EQ(radio.pending_payload_count(), 2);
    EXPECT_TRUE(radio.copy_pending(0, entry));
    expect_channels(entry, {1, 2, 3, 4, 5, 6});
    EXPECT_TRUE(radio.copy_pending(1, entry));
    expect_channels(entry, {7, 8});

    // A channel already in the full packet is not copied into the overflow.
    EXPECT_TRUE(radio.submit_command(radio_code, 3, directolor_open, 1));
    EXPECT_EQ(radio.pending_payload_count(), 2);
    EXPECT_TRUE(radio.copy_pending(0, entry));
    expect_channels(entry, {1, 2, 3, 4, 5, 6});
    EXPECT_TRUE(radio.copy_pending(1, entry));
    expect_channels(entry, {7, 8});

    // An unrelated command (different radio) queued before the overflow stays ahead of it.
    // A close for channel 1 on this radio would supersede that channel instead.
    DirectolorRadio ordered;
    NRF24Component ordered_nrf;
    ordered.set_nrf24(&ordered_nrf);
    ordered.set_listening(false);
    ordered.setup();
    const uint8_t other_radio[4] = {0x66, 0x66, 0x66, 0x66};
    for (uint8_t channel = 1; channel <= 6; channel++)
        EXPECT_TRUE(ordered.submit_command(radio_code, channel, directolor_open, 1));
    EXPECT_TRUE(ordered.submit_command(other_radio, 1, directolor_close, 1));
    EXPECT_TRUE(ordered.submit_command(radio_code, 9, directolor_open, 1));
    EXPECT_EQ(ordered.pending_payload_count(), 3);
    EXPECT_TRUE(ordered.copy_pending(0, entry));
    EXPECT_EQ(entry.action, directolor_open);
    expect_channels(entry, {1, 2, 3, 4, 5, 6});
    EXPECT_TRUE(ordered.copy_pending(1, entry));
    EXPECT_EQ(entry.action, directolor_close);
    EXPECT_EQ(entry.radio_code[0], 0x66);
    expect_channels(entry, {1});
    EXPECT_TRUE(ordered.copy_pending(2, entry));
    EXPECT_EQ(entry.action, directolor_open);
    expect_channels(entry, {9});

    std::cout << "test_queue_merge_channel_cap passed" << std::endl;
}

void test_inflight_merge() {
    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_message_send_repeats(30);
    radio.set_cooldown(0);
    radio.set_listening(false);
    radio.setup();

    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));

    current_millis = 1000;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 0);
    EXPECT_EQ(radio.pending_payload_count(), 0);

    current_millis = 1000 + TX_POWER_UP_SETTLE_MS;
    radio.set_tx_slice_packet_limit(3);
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 3);

    const uint8_t single[] = {1};
    expect_motion_layout(mock_nrf.last_written_, radio_code, single, 1, directolor_open);

    PayloadEntry inflight{};
    EXPECT_TRUE(radio.copy_inflight(inflight));
    expect_channels(inflight, {1});
    EXPECT_TRUE(inflight.send_attempts > 0);

    // A different action does not rewrite the burst that is already on the air.
    EXPECT_TRUE(radio.submit_command(radio_code, 4, directolor_close, 1));
    EXPECT_TRUE(radio.copy_inflight(inflight));
    EXPECT_EQ(inflight.action, directolor_open);
    expect_channels(inflight, {1});
    EXPECT_EQ(radio.pending_payload_count(), 1);
    PayloadEntry queued{};
    EXPECT_TRUE(radio.copy_pending(0, queued));
    EXPECT_EQ(queued.action, directolor_close);
    expect_channels(queued, {4});

    // Same action, new channel: fold into the live frame and restart its repeats.
    EXPECT_TRUE(radio.submit_command(radio_code, 2, directolor_open, 1));
    EXPECT_EQ(radio.pending_payload_count(), 1);
    EXPECT_TRUE(radio.copy_inflight(inflight));
    expect_channels(inflight, {1, 2});
    EXPECT_EQ(inflight.send_attempts, 30);
    EXPECT_TRUE(radio.copy_pending(0, queued));
    EXPECT_EQ(queued.action, directolor_close);

    radio.loop();
    EXPECT_TRUE(mock_nrf.write_count_ > 3);
    const uint8_t both[] = {1, 2};
    expect_motion_layout(mock_nrf.last_written_, radio_code, both, 2, directolor_open);

    std::cout << "test_inflight_merge passed" << std::endl;
}

void test_pipelining_switch_boots_off_without_radio() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_listening(false);
    radio.setup();

    DirectolorTxPipeliningSwitch pipelining;
    pipelining.set_parent(&radio);
    pipelining.setup();

    EXPECT_TRUE(!pipelining.state);
    EXPECT_EQ(pipelining.publish_count_, 1);
    EXPECT_TRUE(!radio.tx_pipelining_enabled());
    EXPECT_EQ(mock_nrf.set_tx_pipelining_count_, 0);
    EXPECT_EQ(mock_nrf.enable_dynamic_ack_count_, 0);
    EXPECT_EQ(mock_nrf.write_count_, 0);
    EXPECT_EQ(mock_nrf.power_up_count_, 0);
    EXPECT_EQ(mock_nrf.chip_connected_reads_, 0);

    // Turning the switch on is a user action. It arms the driver and enables
    // dynamic ACK, and it does not transmit or power the radio by itself.
    pipelining.write_state(true);
    EXPECT_TRUE(pipelining.state);
    EXPECT_TRUE(radio.tx_pipelining_enabled());
    EXPECT_TRUE(mock_nrf.tx_pipelining_);
    EXPECT_EQ(mock_nrf.set_tx_pipelining_count_, 1);
    EXPECT_EQ(mock_nrf.enable_dynamic_ack_count_, 1);
    EXPECT_EQ(mock_nrf.write_count_, 0);
    EXPECT_EQ(mock_nrf.power_up_count_, 0);

    pipelining.write_state(false);
    EXPECT_TRUE(!pipelining.state);
    EXPECT_TRUE(!radio.tx_pipelining_enabled());
    EXPECT_TRUE(!mock_nrf.tx_pipelining_);
    EXPECT_EQ(mock_nrf.set_tx_pipelining_count_, 2);
    // EN_DYN_ACK stays latched; the legacy pulse tolerates the bit already being set.
    EXPECT_EQ(mock_nrf.enable_dynamic_ack_count_, 1);
    EXPECT_EQ(mock_nrf.write_count_, 0);

    std::cout << "test_pipelining_switch_boots_off_without_radio passed" << std::endl;
}

void test_pipelining_waits_for_ready_then_keeps_burst() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_message_send_repeats(6);
    radio.set_cooldown(0);
    radio.set_listening(false);
    radio.setup();

    mock_nrf.ready_ = false;
    radio.set_tx_pipelining_enabled(true);
    EXPECT_TRUE(mock_nrf.tx_pipelining_);
    EXPECT_EQ(mock_nrf.enable_dynamic_ack_count_, 0);

    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));
    current_millis = 1000;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 0);
    EXPECT_EQ(mock_nrf.power_up_count_, 0);
    EXPECT_EQ(mock_nrf.enable_dynamic_ack_count_, 0);
    EXPECT_EQ(radio.pending_payload_count(), 1);

    mock_nrf.ready_ = true;
    radio.loop(); // now ready: latch dynamic ACK, power up, wait for settle
    EXPECT_EQ(mock_nrf.enable_dynamic_ack_count_, 1);
    EXPECT_EQ(mock_nrf.write_count_, 0);
    EXPECT_TRUE(mock_nrf.powered_);

    // One failed write_fast still counts as a repeat and adds a recovery standby.
    // The every-3-packet flush and the final standby stay in place.
    mock_nrf.fail_writes_remaining_ = 1;
    current_millis += TX_POWER_UP_SETTLE_MS;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 6);
    EXPECT_EQ(mock_nrf.standby_count_, 3);
    EXPECT_EQ(radio.pending_payload_count(), 0);
    EXPECT_TRUE(!mock_nrf.powered_);

    std::cout << "test_pipelining_waits_for_ready_then_keeps_burst passed" << std::endl;
}

void test_tx_standby_failure_still_finishes_payload() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_message_send_repeats(3);
    radio.set_cooldown(0);
    radio.set_listening(false);
    radio.setup();
    mock_nrf.fail_standby_ = true;

    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));
    current_millis = 2000;
    radio.loop();
    current_millis += TX_POWER_UP_SETTLE_MS;
    radio.loop();

    EXPECT_EQ(mock_nrf.write_count_, 3);
    EXPECT_TRUE(mock_nrf.standby_count_ > 0);
    EXPECT_EQ(radio.pending_payload_count(), 0);
    EXPECT_TRUE(!mock_nrf.powered_);

    std::cout << "test_tx_standby_failure_still_finishes_payload passed" << std::endl;
}

void test_not_ready_skips_send_without_spi_probe() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_listening(false);
    radio.setup();
    mock_nrf.ready_ = false;

    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));
    current_millis = 3000;
    radio.loop();
    current_millis += TX_POWER_UP_SETTLE_MS;
    radio.loop();

    EXPECT_EQ(mock_nrf.write_count_, 0);
    EXPECT_EQ(mock_nrf.power_up_count_, 0);
    EXPECT_EQ(mock_nrf.chip_connected_reads_, 0);
    EXPECT_EQ(radio.pending_payload_count(), 1);

    std::cout << "test_not_ready_skips_send_without_spi_probe passed" << std::endl;
}

void test_cover_restore_publishes_without_rf() {
    using esphome::directolor_cover::DIRECTOLOR_COVER_NO_RESTORE;
    using esphome::directolor_cover::DirectolorCover;
    using esphome::cover::Cover;
    using esphome::cover::CoverRestoreState;

    NRF24Component mock_nrf;
    DirectolorRadio radio;
    radio.set_nrf24(&mock_nrf);
    radio.set_listening(false);

    DirectolorCover shade;
    shade.set_radio_hub(&radio);
    shade.position = 0.9f;
    shade.tilt = 0.8f;

    CoverRestoreState saved{};
    saved.position = 0.25f;
    saved.tilt = 0.5f;

    // Default mode is RESTORE. apply() publishes the saved position and must
    // not enqueue or transmit a shade command.
    Cover::clear_test_restore();
    Cover::set_test_restore(saved);
    const int writes_before = mock_nrf.write_count_;
    const int power_up_before = mock_nrf.power_up_count_;
    shade.setup();

    EXPECT_EQ(mock_nrf.write_count_, writes_before);
    EXPECT_EQ(mock_nrf.power_up_count_, power_up_before);
    EXPECT_EQ(radio.pending_payload_count(), 0);
    EXPECT_TRUE(shade.position == 0.25f);
    EXPECT_TRUE(shade.tilt == 0.5f);
    EXPECT_EQ(shade.publish_count_, 1);

    // NO_RESTORE still reads the preference (so later commands can save) but
    // does not publish it and still does not touch the radio.
    shade.position = 0.9f;
    shade.tilt = 0.8f;
    shade.set_restore_mode(DIRECTOLOR_COVER_NO_RESTORE);
    Cover::set_test_restore(saved);
    const int publishes_before = shade.publish_count_;
    shade.setup();

    EXPECT_EQ(mock_nrf.write_count_, writes_before);
    EXPECT_EQ(mock_nrf.power_up_count_, power_up_before);
    EXPECT_EQ(radio.pending_payload_count(), 0);
    EXPECT_TRUE(shade.position == 0.9f);
    EXPECT_TRUE(shade.tilt == 0.8f);
    EXPECT_EQ(shade.publish_count_, publishes_before);
    Cover::clear_test_restore();

    std::cout << "test_cover_restore_publishes_without_rf passed" << std::endl;
}

static int count_op(const NRF24Component &radio, const char *name) {
    int count = 0;
    for (size_t i = 0; i < radio.ops_.size(); i++) {
        if (radio.ops_[i] == name)
            count++;
    }
    return count;
}

void test_position_math() {
    using esphome::directolor_cover::position_from_elapsed;
    EXPECT_NEAR(position_from_elapsed(0.0f, 1.0f, 5000, 10000), 0.5, 0.001);
    EXPECT_NEAR(position_from_elapsed(1.0f, -1.0f, 2500, 10000), 0.75, 0.001);
    EXPECT_NEAR(position_from_elapsed(0.2f, 1.0f, 100000, 1000), 1.0, 0.001);
    EXPECT_NEAR(position_from_elapsed(0.2f, -1.0f, 100000, 1000), 0.0, 0.001);
    EXPECT_NEAR(position_from_elapsed(0.4f, 1.0f, 1000, 0), 0.4, 0.001);
    EXPECT_NEAR(position_from_elapsed(-0.2f, 1.0f, 0, 0), 0.0, 0.001);
    EXPECT_NEAR(position_from_elapsed(1.5f, -1.0f, 0, 0), 1.0, 0.001);
    std::cout << "test_position_math passed" << std::endl;
}

void test_cover_position_tracks_from_tx() {
    using esphome::cover::COVER_OPERATION_CLOSING;
    using esphome::cover::COVER_OPERATION_IDLE;
    using esphome::cover::COVER_OPERATION_OPENING;
    using esphome::cover::CoverCall;
    using esphome::directolor_cover::DirectolorCover;

    NRF24Component mock_nrf;
    DirectolorRadio radio;
    radio.set_nrf24(&mock_nrf);
    radio.set_listening(false);
    radio.set_directolor_code_attempts(1);
    radio.set_message_send_repeats(2);
    radio.set_cooldown(0);
    radio.setup();

    DirectolorCover shade;
    shade.set_radio_hub(&radio);
    shade.set_channel(1);
    shade.set_movement_duration(10.0f);
    shade.set_tilt_supported(true);
    shade.set_tilt_duration(5000);
    std::vector<uint8_t> code{0x11, 0x11, 0x38, 0x28};
    shade.set_radio_code(code);
    shade.position = 0.0f;
    shade.tilt = 0.0f;
    shade.setup();

    CoverCall open_call;
    open_call.set_position(1.0f);
    shade.control(open_call);
    EXPECT_NEAR(shade.position, 0.0, 0.001);
    EXPECT_EQ(shade.current_operation, COVER_OPERATION_IDLE);
    EXPECT_EQ(radio.pending_payload_count(), 1);

    current_millis = 2000;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 0);
    current_millis = 2000 + TX_POWER_UP_SETTLE_MS;
    radio.loop();
    const uint32_t t0 = 2000 + TX_POWER_UP_SETTLE_MS;
    EXPECT_EQ(shade.current_operation, COVER_OPERATION_OPENING);
    EXPECT_NEAR(shade.position, 0.0, 0.05);

    current_millis = t0 + 5000;
    shade.loop();
    EXPECT_NEAR(shade.position, 0.5, 0.02);
    EXPECT_EQ(shade.current_operation, COVER_OPERATION_OPENING);

    current_millis = t0 + 10000;
    shade.loop();
    EXPECT_NEAR(shade.position, 1.0, 0.02);
    EXPECT_EQ(shade.current_operation, COVER_OPERATION_IDLE);

    // Partial close: the stop timer starts at TX time, and an interrupt freezes
    // the interpolated position instead of jumping to the new target.
    CoverCall half;
    half.set_position(0.5f);
    shade.control(half);
    current_millis = 30000;
    radio.loop();
    current_millis = 30000 + TX_POWER_UP_SETTLE_MS;
    radio.loop();
    const uint32_t t1 = 30000 + TX_POWER_UP_SETTLE_MS;
    current_millis = t1 + 2500;
    shade.loop();
    EXPECT_NEAR(shade.position, 0.75, 0.02);
    EXPECT_EQ(shade.current_operation, COVER_OPERATION_CLOSING);

    CoverCall back_open;
    back_open.set_position(1.0f);
    shade.control(back_open);
    EXPECT_NEAR(shade.position, 0.75, 0.02);
    EXPECT_EQ(shade.current_operation, COVER_OPERATION_IDLE);

    // Replace that reopen with another partial close so the stop timer, not an
    // end-of-travel guess, is what freezes the position.
    CoverCall again;
    again.set_position(0.5f);
    shade.control(again);
    current_millis = 50000;
    radio.loop();
    current_millis = 50000 + TX_POWER_UP_SETTLE_MS;
    radio.loop();
    const uint32_t t2 = 50000 + TX_POWER_UP_SETTLE_MS;
    current_millis = t2 + 2500;
    shade.fire_due_timeouts();
    EXPECT_NEAR(shade.position, 0.5, 0.02);
    EXPECT_EQ(shade.current_operation, COVER_OPERATION_IDLE);

    shade.tilt = 0.0f;
    CoverCall tilt;
    tilt.set_tilt(1.0f);
    shade.control(tilt);
    current_millis = 70000;
    radio.loop();
    current_millis = 70000 + TX_POWER_UP_SETTLE_MS;
    radio.loop();
    const uint32_t t3 = 70000 + TX_POWER_UP_SETTLE_MS;
    current_millis = t3 + 2500;
    shade.loop();
    EXPECT_NEAR(shade.tilt, 0.5, 0.02);
    EXPECT_EQ(shade.current_operation, COVER_OPERATION_OPENING);

    std::cout << "test_cover_position_tracks_from_tx passed" << std::endl;
}

void test_supersede_and_stop_priority() {
    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_listening(false);
    radio.setup();

    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));
    EXPECT_TRUE(radio.submit_command(radio_code, 2, directolor_open, 1));
    EXPECT_TRUE(radio.submit_command(radio_code, 3, directolor_close, 1));
    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_stop, 1));

    EXPECT_EQ(radio.pending_payload_count(), 3);
    PayloadEntry entry{};
    EXPECT_TRUE(radio.copy_pending(0, entry));
    EXPECT_EQ(entry.action, directolor_stop);
    expect_channels(entry, {1});
    EXPECT_TRUE(radio.copy_pending(1, entry));
    EXPECT_EQ(entry.action, directolor_open);
    expect_channels(entry, {2});
    EXPECT_TRUE(radio.copy_pending(2, entry));
    EXPECT_EQ(entry.action, directolor_close);
    expect_channels(entry, {3});

    DirectolorRadio live;
    NRF24Component live_nrf;
    live.set_nrf24(&live_nrf);
    live.set_listening(false);
    live.set_message_send_repeats(40);
    live.set_cooldown(0);
    live.set_tx_slice_packet_limit(4);
    live.setup();
    EXPECT_TRUE(live.submit_command(radio_code, 1, directolor_open, 1));
    current_millis = 9000;
    live.loop();
    current_millis = 9000 + TX_POWER_UP_SETTLE_MS;
    live.loop();
    EXPECT_EQ(live_nrf.write_count_, 4);
    PayloadEntry inflight{};
    EXPECT_TRUE(live.copy_inflight(inflight));
    EXPECT_EQ(inflight.action, directolor_open);

    EXPECT_TRUE(live.submit_command(radio_code, 1, directolor_close, 1));
    EXPECT_TRUE(!live.copy_inflight(inflight));
    EXPECT_EQ(live.pending_payload_count(), 1);
    EXPECT_TRUE(live.copy_pending(0, entry));
    EXPECT_EQ(entry.action, directolor_close);
    expect_channels(entry, {1});

    std::cout << "test_supersede_and_stop_priority passed" << std::endl;
}

void test_listening_deferred_during_burst() {
    const uint8_t radio_code[4] = {0x11, 0x11, 0x38, 0x28};
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_listening(false);
    radio.set_message_send_repeats(40);
    radio.set_cooldown(0);
    radio.set_tx_slice_packet_limit(5);
    radio.setup();

    EXPECT_TRUE(radio.submit_command(radio_code, 1, directolor_open, 1));
    current_millis = 11000;
    radio.loop();
    current_millis = 11000 + TX_POWER_UP_SETTLE_MS;
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 5);
    EXPECT_TRUE(mock_nrf.powered_);

    const int starts_before = count_op(mock_nrf, "start_listening");
    const int downs_before = mock_nrf.power_down_count_;
    radio.set_listening(true);
    radio.loop();
    EXPECT_EQ(mock_nrf.write_count_, 10);
    EXPECT_EQ(count_op(mock_nrf, "start_listening"), starts_before);
    EXPECT_EQ(mock_nrf.power_down_count_, downs_before);

    radio.set_tx_slice_packet_limit(0);
    radio.loop();
    EXPECT_TRUE(count_op(mock_nrf, "start_listening") > starts_before);

    std::cout << "test_listening_deferred_during_burst passed" << std::endl;
}

void test_rx_bounds_and_channel_debounce() {
    DirectolorRadio radio;
    NRF24Component mock_nrf;
    radio.set_nrf24(&mock_nrf);
    radio.set_listening(true);
    radio.setup();
    radio.loop();

    uint8_t tiny[4] = {0x10, 0xC0, 0x11, 0x00};
    mock_nrf.trigger_incoming(tiny, 4);
    EXPECT_TRUE(!radio.has_sniffed_code());
    EXPECT_EQ(radio.rx_accept_count(), 0);

    uint8_t learn[32] = {0};
    learn[0] = 0xAA;
    learn[1] = 0xBB;
    learn[2] = 0xC0;
    learn[3] = 0x11;
    learn[4] = 0x00;
    learn[5] = 0x05;
    learn[9] = 0xCC;
    learn[10] = 0xDD;
    mock_nrf.trigger_incoming(learn, 32);
    EXPECT_TRUE(radio.has_sniffed_code());

    uint8_t short_frame[8] = {0};
    short_frame[0] = 0x10;
    mock_nrf.trigger_incoming(short_frame, 8);
    EXPECT_EQ(radio.rx_accept_count(), 0);

    uint8_t short_len[32] = {0};
    short_len[0] = 4;
    mock_nrf.trigger_incoming(short_len, 32);
    EXPECT_EQ(radio.rx_accept_count(), 0);

    uint8_t huge[32] = {0};
    huge[0] = 0xF0;
    mock_nrf.trigger_incoming(huge, 32);
    EXPECT_EQ(radio.rx_accept_count(), 0);

    auto command = [](uint8_t channel, uint8_t action) {
        uint8_t frame[32] = {0};
        frame[0] = 0x11;
        frame[4] = 0xFF;
        frame[5] = 0xFF;
        frame[6] = 0xCC;
        frame[7] = 0xDD;
        frame[8] = 0x86;
        frame[11] = channel;
        frame[16] = action;
        return std::vector<uint8_t>(frame, frame + 32);
    };

    current_millis = 100;
    std::vector<uint8_t> first = command(1, directolor_open);
    mock_nrf.trigger_incoming(first.data(), 32);
    EXPECT_EQ(radio.rx_accept_count(), 1);
    EXPECT_EQ(radio.last_rx_channel(), 1);

    current_millis = 200;
    mock_nrf.trigger_incoming(first.data(), 32);
    EXPECT_EQ(radio.rx_accept_count(), 1);

    current_millis = 250;
    std::vector<uint8_t> other = command(2, directolor_open);
    mock_nrf.trigger_incoming(other.data(), 32);
    EXPECT_EQ(radio.rx_accept_count(), 2);
    EXPECT_EQ(radio.last_rx_channel(), 2);

    std::cout << "test_rx_bounds_and_channel_debounce passed" << std::endl;
}

int main() {
    test_payload_queue();
    test_payload_matching();
    test_non_blocking_dense_send();
    test_power_down_and_cooldown_between_payloads();
    test_queue_full_drop();
    test_burst_yields_when_time_advances();
    test_print_transmitted_packets();
    test_queue_merge();
    test_queue_merge_channel_cap();
    test_inflight_merge();
    test_pipelining_switch_boots_off_without_radio();
    test_pipelining_waits_for_ready_then_keeps_burst();
    test_tx_standby_failure_still_finishes_payload();
    test_not_ready_skips_send_without_spi_probe();
    test_cover_restore_publishes_without_rf();
    test_position_math();
    test_cover_position_tracks_from_tx();
    test_supersede_and_stop_priority();
    test_listening_deferred_during_burst();
    test_rx_bounds_and_channel_debounce();

    std::cout << "Ran " << tests_run << " assertions, " << tests_failed << " failed." << std::endl;
    if (tests_failed != 0) {
        return 1;
    }
    std::cout << "All tests passed successfully!" << std::endl;
    return 0;
}
