# ESP32-C6 I2S bit-rate test

Checks whether the ESP32-C6 can output a continuous 1-bit stream at 80 Mbit/s,
which is what channel3 relies on, before anyone ports the video code.

The I2S driver won't configure anything faster than 40 Mbit/s (it requires an
MCLK divider of at least 2), so this test starts the driver at 20 Mbit/s and
then writes the MCLK and BCLK divider registers directly. The whole DMA ring is
preloaded once and left looping with auto-clear off, so the output runs with no
CPU involvement. Any gap in the stream shows up as a phase jump.

## Build and flash

Tested to compile with ESP-IDF v5.4.2.

```bash
idf.py set-target esp32c6
idf.py build flash monitor
```

## Pins

| Signal | GPIO | Notes |
|---|---|---|
| Bitstream | 2 | Antenna, scope, or SDR here |
| I2S bit clock | 3 | Measure this to read the real bit rate. Set `BCLK_GPIO` to -1 to turn it off |
| Next step | 9 | BOOT button (or the web page, below) |

## Steps (press BOOT or use the web page to advance)

| # | MCLK div | BCLK div | Rate | Pattern | What to check |
|---|---|---|---|---|---|
| 1 | – | – | off | none | Transmitter off. Wi-Fi baseline |
| 2 | 2 | 4 | 20 Mbps | square | 10 MHz on data, 20 MHz on BCLK. Sanity baseline |
| 3 | 2 | 2 | 40 Mbps | square | 20 MHz on data, 40 MHz BCLK |
| 4 | 1 | 2 | 80 Mbps | square | 40 MHz on data, 80 MHz BCLK. Outside the driver's limits |
| 5 | 2 | 1 | 80 Mbps | square | Same target, the other way. Outside the driver's limits |
| 6–8 | as 3/4/5 | | 40/80 | carrier | Energy at 61.25 MHz (NTSC channel 3 video) on an SDR |
| 9–11 | as 3/4/5 | | 40/80 | keyed carrier | Carrier for half the ring, off for half. On/off bands must be evenly spaced; uneven spacing means DMA gaps |

The carrier pattern is a 1-bit cosine at 61.25 MHz folded into the first Nyquist
zone (18.75 MHz at both 40 and 80 Mbps). At 80 Mbps the 61.25 MHz image is the
first image; at 40 Mbps it's the second, so expect it about 14 dB weaker.

## Wi-Fi coexistence test

On the ESP8266, the transmitter's spurs made the chip's own Wi-Fi slow or
unusable (cnlohr/channel3 issues #9 and #27). The C6 has the same problem
available, so the firmware also runs an access point:

- SSID `c6rate`, password `channel3test`, channel 6
- `http://192.168.4.1/` shows the current step, with links to change it
- `/blob?kb=N` streams N KiB (default 1024) for a throughput measurement
- `/next` and `/step?n=K` change the step without touching the board
- The serial console logs each station's RSSI every 5 s, and every
  disconnect with its reason code

Join the AP from a laptop and, at each step, run:

```bash
curl -s -o /dev/null -w "%{speed_download} B/s\n" "http://192.168.4.1/blob?kb=4096"
```

```bash
ping -c 50 192.168.4.1
```

Measure step 1 (transmitter off) first. Then compare each transmitting step
with the antenna wire attached. Watch for: throughput dropping well below the
baseline, ping loss or latency spikes, RSSI dropping, and disconnects in the
log. If Wi-Fi only falls apart with the antenna attached, it's the radiated
signal, and a shorter wire or a series resistor is the fix the original project
needed. If it's bad even with no antenna, the problem is inside the chip.

Wi-Fi channel 6 is a guess. If one channel is bad, change `AP_CHANNEL` in
`main/wifi_test.c` and try 1 and 11; the original's issues suggest the
interference depends on frequency.

## Reading the results

- **BCLK reads 80 MHz on step 3 or 4 and the square wave is clean**: the clock
  is there. Then confirm that the 40 MHz square on GPIO2 isn't a smeared mess.
  I2S data on the C6 goes through the GPIO matrix, and whether the matrix
  passes 80 MHz cleanly is unknown.
- **BCLK reads something else (40 MHz, 160 MHz, nothing)**: that divider
  combination isn't supported. If both 80 Mbps steps fail, the port has to run
  at 40 Mbps with regenerated tables (704 bits per 17.6 µs line instead of 1408).
- **Keyed steps show irregular on/off spacing, or the carrier has sidebands at
  the ring rate**: DMA isn't gapless at that rate.

A 100 MHz scope is marginal for the 80 MHz checks. An RTL-SDR tuned to 61.25 MHz
for steps 5–10 is the more useful tool.
