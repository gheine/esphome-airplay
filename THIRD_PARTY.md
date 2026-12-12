# Third-party code

The code in this repository is licensed under the GPLv3 (see `LICENSE`), except for the vendored code below,
which keeps its original license. Each vendored directory carries its license text.

## Apple ALAC decoder — `components/airplay_alac/`

| | |
|---|---|
| Source | https://github.com/philippe44/alac, `codec/` at commit `30e526563714325ff384968e116060c4ed606f06` (a mirror of Apple's ALAC release) |
| License | Apache License 2.0, `components/airplay_alac/LICENSE` |
| Files | `ALACDecoder.*`, `ALACBitUtilities.*`, `ALACAudioTypes.h`, `ag_dec.c`, `aglib.h`, `dp_dec.c`, `dplib.h`, `matrix_dec.c`, `matrixlib.h`, `EndianPortable.*` |
| Local changes | Each marked `// esphome-airplay:`. `ALACDecoder.cpp`: a partial frame may not claim more samples than `frameLength`, which sizes the decoder's buffers and the caller's output. `ALACAudioTypes.h`: `-Wmultichar` is silenced for its four-character codes. The encoder files and the repo's stray `codec/APPLE_LICENSE.txt` are not included. `alac_wrapper.*` is our own code (GPLv3). |

## RAOP receiver — `components/airplay_raop/`

| | |
|---|---|
| Source | https://github.com/sle118/squeezelite-esp32, `components/raop/` on `master-v4.3` at commit `ee1720c7556ffec5f43329aadd47c20546bdbb79` |
| License | MIT (philippe44; James Laird for `rtp.c`; Matt Stevens for `dmap_parser.c/h`, from https://github.com/mattstevens/dmap-parser 1.2.1, which carry no header of their own), `raop_sink.h` Public Domain/CC0; `components/airplay_raop/LICENSE` |
| Files | `raop.c/h`, `rtp.c/h`, `util.c/h`, `platform.h`, `raop_sink.h`, `dmap_parser.c/h` |
| Not included | `raop_sink.c` (squeezelite glue, replaced by `components/airplay/`), squeezelite's GPLv3 `log_util.h` (replaced by our own) |

Local changes, each marked `// esphome-airplay:` in the source:

| File | Change |
|---|---|
| `raop.c` | `port` parameter instead of a fixed 5000; context allocated through `raop_alloc_context()`, the RTSP stack apart from it through `raop_alloc_task_stack()`; a failed mDNS registration is logged; the shutdown waits at most 5 s for the RTSP task |
| `raop.c` | a second connection waits and takes over the session only when it sends a full ANNOUNCE; it may send OPTIONS meanwhile, anything else or 5 s of silence closes it; a failing `accept()` is retried after 100 ms instead of spinning; sessions that end without TEARDOWN raise `RAOP_STOP` |
| `raop.c` | RTSP sockets get 2 s send and receive timeouts |
| `raop.c` | `handle_rtsp` returns its success instead of closing the socket itself, so the RTSP thread cleans up once |
| `raop.c` | bounds on sender input: Apple-Challenge length; a 16-byte AES IV and key; the RSA input must be one key length and RSA results are checked; ANNOUNCE without a body and SDP attributes without a value are refused; a second SETUP while RTP runs is refused; RTP-Info is optional on FLUSH; a malformed volume is ignored |
| `raop.c` | the Apple-Challenge uses the address of the RTSP connection |
| `raop.c`, `raop_sink.h` | new `RAOP_SENDER` event with the sender's `X-Apple-Client-Name` (or address) on ANNOUNCE |
| `raop.c` | mbedtls 3.x: RNG for key parsing and private-key operations, `mbedtls_rsa_get_len()`, AUTH as a PKCS#1 v1.5 sign with `MD_NONE` |
| `raop.c`, `raop.h`, `raop_sink.h` | the DACP remote control removed: `raop_cmd`, the mDNS remote search and their state, and the events only `raop_cmd` took (pause, next, volume up, ...) |
| `raop.c` | `tskNO_AFFINITY`; `SCNu32` format |
| `raop.c`, `raop_sink.h` | new `RAOP_REMOTE` event with the DACP-ID and Active-Remote headers and the sender's address on ANNOUNCE; the component runs the remote control |
| `raop.c` | the TXT record advertises text metadata only (`md=0`); in the DMAP metadata a repeated field replaces the earlier one instead of leaking, the fields are freed when parsing fails, `SCNu32`/`PRIu32` for the timestamp |
| `dmap_parser.c` | a field length is checked against the bytes left without forming an out-of-range pointer (it wrapped on 32-bit targets); containers nest at most 8 levels deep |
| `raop.c`, `rtp.c`, `util.c` | log arguments match their format strings (`raop_log` is checked as printf-like) |
| `raop_sink.h` | `raop_sink_init`, `raop_sink_deinit` and `raop_disconnect` removed; they belong to the unvendored `raop_sink.c` |
| `rtp.c` | decoder header from `airplay_alac`; 6 KB stack, allocated apart from the context through `raop_alloc_task_stack()`; context through `raop_alloc_context()`; the task starts only when the setup succeeded; IDF 5 config names; `alac_init` array size |
| `rtp.c` | frames leave the jitter buffer only within `hold` ms of their playtime; a 20 ms timer also pushes due frames when no packet arrives (stall detection rescaled to 30 s) |
| `rtp.c` | at most 12 fmtp values; frame sizes above a packet's capacity and formats other than 16-bit stereo are refused; a packet that does not decode plays as silence |
| `rtp.c` | the jitter buffer holds a power of two of frames (512 or 1024), so `BUFIDX` does not collide when the sequence number wraps |
| `rtp.c`, `raop_sink.h` | new `RAOP_PACKET` event for each packet that is lost, late, recovered or does not decode, for the component's diagnostic counters |
| `util.c` | `http_parse`: the method is read into at most 15 characters, at most 23 headers, Content-Length 0 to 16 KB, the body allocation is checked and a short body fails the request; `kd_add` skips a missing value (no CSeq) |
| `util.c` | `get_localhost()` uses `esp_netif` instead of the removed `tcpip_adapter` |
| `platform.h` | `min`/`max` macros hidden from C++; `raop_alloc_context()` and `raop_alloc_task_stack()` declarations |
