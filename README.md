ESP32 + NRF24L01+ ESPHOME library to control Levolor blinds

This is a library known to work with ESP32 and NRF24L01+. It allows direct control of Levolor blinds by replaying stored remote codes. The easiest way to use this is to install the library and open the Directolor example. You can then clone one of the Directolor remotes to a remote you own. Then you can program your shades to the new cloned remote or using Directolor and control the blinds with either Directolor or your own remote.

This differs from Wevolor (https://wevolor.com/) in that you DON'T need a Levolor 6 button remote.

Typical usage:
  Install the solution to your ESP32 by including the example below and modifying to fit your needs.  Don't worry about the radio_code just yet.

  Once it is compiled, click on "VISIT" in ESPHome to get to the web interface.  Make sure that "Directolor Radio Listening" switch is turned on.  

  Press the blind control buttons on your existing remote a few times

  View the ESPHome device logs and look for something like: 
```
15:51:57	[I]	[directolor_radio:063]	Found Remote with address: [0x11, 0x11, 0x38, 0x28]
15:51:57	[I]	[directolor_radio:205]	Now listening for 3-byte payloads on address: [C0, 11, 11]
15:51:57	[I]	[directolor_radio:157]	Received Stop from: 11:11:38:28
15:52:00	[I]	[directolor_radio:157]	Received Close from: 11:11:38:28
15:52:01	[I]	[directolor_radio:157]	Received Open from: 11:11:38:28
15:52:02	[I]	[directolor_radio:157]	Received Tilt Close from: 11:11:38:28
```
Copy the bytes from your remote into the radio_code below, keeping the same format.  For the example above, you'd use:
```
radio_code: [0x11, 0x11, 0x38, 0x28]
```

You've now cloned your remote into directolor.  Test that you can control your shades via the web interface buttons. 

You can include multiple `- path: directolor_cover.yaml` sections — typically one for each shade.

| Parameter                    | Description |
|-----------------------------|-------------|
| `id`                        | Any valid ESPHome ID (used internally to reference this cover) |
| `name`                      | Friendly name for the shade in Home Assistant |
| `radio_code`                | 4-byte radio code as a hex list (e.g. `[0x11, 0x11, 0x38, 0x28]`). Clone from logs or use random values and join your blind to it. |
| `channel`                   | Channel number of the blind on your original remote (1–15) |
| `movement_duration`         | Time it takes for the blind to fully open or close (e.g. `18s`). Omit this if you only want basic open/close (no position control). |
| `tilt_duration`             | Time for a full tilt, default `5000ms`. Used the same way as `movement_duration` to estimate tilt while the blind is moving. |
| `tilt_supported`            | `true` if the blind supports tilt functions |
| `restore_mode`              | `RESTORE` (default) republishes the last known position and tilt after a reboot. This does not transmit an nRF24 command and does not move the blind. `NO_RESTORE` leaves that saved position unpublished. |
| `disable_favorite_support`  | Set to `true` to disable "Go to Favorite" and "Set Favorite" buttons in Home Assistant and ESPHome webserver (you can enable them manually via the HA UI) and exclude them from the ESPHome webserver if you are using version 3 |
| `disable_program_support`   | Set to `true` to disable "Duplicate", "Join", and "Remove" buttons in Home Assistant and ESPHome webserver (you can enable them manually via the HA UI) and exclude them from the ESPHome webserver if you are using version 3 |

`restore_mode` uses ESPHome's cover preference. The favorite, duplicate, join, and remove buttons are stateless actions, so they have no position to keep. The "Directolor Radio Listening" switch already restores with `restore_mode: RESTORE_DEFAULT_ON`.

The `directolor_radio` hub also publishes an **NRF24 TX Pipelining** switch (`nrf24_tx_pipelining`). It defaults to OFF and always publishes OFF at boot without writing the radio or transmitting, so a reboot matches today's CE-per-packet bursts. Turn it on to opt into the RF24 `writeFast` cadence (`set_tx_pipelining(true)` and `enable_dynamic_ack()`). The burst shape stays the same either way: `tx_standby` every 3 packets, with no extra delay between those packets. This branch pins `nrf24_espidf` to commit `06a94e5261fcf4c448be1b77c4eeda6f375f804a` ([PR #8](https://github.com/loucks1/nrf24_espidf/pull/8)) for that A/B test. Do not merge until the blinds have been regression-tested. When that pin moves to `main`, point it at a release tag or full SHA rather than the moving branch.

Below are substitutions that you can use to change pins and default behavior.  Use what I have provided unless you have a good reason and know what you're doing.  

| Parameter               | Default   | Description |
|-------------------------|-----------|-------------|
| `clk_pin`               | GPIO18    | SPI Clock pin |
| `mosi_pin`              | GPIO23    | SPI MOSI pin |
| `miso_pin`              | GPIO19    | SPI MISO pin |
| `cs_pin`                | GPIO21    | Chip Select (CS) pin for the nRF24 module |
| `ce_pin`                | GPIO22    | Chip Enable (CE) pin for the nRF24 module |
| `payload_send_attempts` | 3         | Number of distinct code payloads generated per command (each with its own CRC/random) |
| `payload_send_repeats`  | 513       | Number of times each payload is repeated on air (reliability vs speed) |
| `intermessage_cooldown` | 100       | ms pause between successive distinct payloads (not between packet repeats). Radio is powered down during this gap. |
| `pa_level`              | MAX       | NRF24L01+ transmit level (MIN, LOW, HIGH, MAX) |
| `data_rate`             | 2MHz      | NRF24L01+ data rate (e.g. 1MHz, 2MHz) |

Each time you send a code, Directolor will generate `{payload_send_attempts}` payloads (separate CRCs). Each payload is transmitted `{payload_send_repeats}` times back-to-back (`tx_standby` every 3 packets) on a FreeRTOS task pinned to core 0, which is not the core ESPHome's loop uses. That keeps the ESPHome loop and Wi-Fi responsive for the whole burst. After each payload the radio is powered down for `{intermessage_cooldown}` ms, then given 5 ms for the nRF24 oscillator to settle before the next burst. A newer command for the same channel replaces an older queued or in-flight one; Stop is placed at the front of the queue.

The blind transmit address is the five register bytes `00 00 06 04 06`, passed to `open_writing_pipe(const uint8_t*)`. That is the byte order `open_writing_pipe(0x060406)` wrote before [nrf24_espidf PR #3](https://github.com/loucks1/nrf24_espidf/pull/3) switched `uint64_t` addresses to LSB-first. The byte-array form keeps the on-air address the same on either library version.


```yaml
# example configuration:

  directolor:
    url:  https://github.com/loucks1/Directolor-ESPHome
    # TODO: When this branch is merged, repin ref to main or a release tag.
    ref: fix/review-and-async-tx
    refresh: 0s
    files:
      - path: plumbing.yaml
      - path: directolor_cover.yaml
        vars:
          id: test_blind
          name: Test Blind
          radio_code:   [0x11, 0x11, 0x38, 0x28]
          tilt_supported: true
          channel: 1
          disable_favorite_support: true
          disable_program_support: true
          radio_hub_id: my_directolor_radio 
      - path: directolor_cover.yaml
        vars:
          id: example_blind
          name: Example Blind
          radio_code:   [0x11, 0x11, 0x38, 0x28]
          tilt_supported: false
          channel: 2
          movement_duration: 17s
          disable_favorite_support: true
          disable_program_support: true
          radio_hub_id: my_directolor_radio 
```



To connect the ESP32 to the NRF24L01+ connect:
<br>Solder a 10 µF electrolytic (or 10 µF + 0.1 µF ceramic) directly across the module's VCC and GND pins, as close to the chip as possible. nRF24 modules — especially PA+LNA boards at HIGH/MAX — sag the 3.3 V rail during transmit and drop packets without that capacitor.
<table>
  <tr>
    <th>ESP32 pin</th>
    <th>rf24 pin</th>
  </tr>
  <tr>
    <td>ground</td>
    <td>1</td>
  </tr>
  <tr>
    <td>3.3v</td>
    <td>2</td>
  </tr>
  <tr>
    <td>22</td>
    <td>3 (CE)</td>
  </tr>
  <tr>
    <td>21</td>
    <td>4 (CSN)</td>
  </tr>
  <tr>
    <td>18</td>
    <td>5 (SCK)</td>
  </tr>
  <tr>
    <td>23</td>
    <td>6 (MOSI)</td>
  </tr>
    <tr>
    <td>19</td>
    <td>7 (MISO)</td>
  </tr>
</table>
