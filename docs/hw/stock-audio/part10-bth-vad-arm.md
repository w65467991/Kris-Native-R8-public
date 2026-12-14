# Part 10. Arm the stock BTH keyword stream from the AP

Reference is 1.0.4.12 on the glasses. AP and BTH addresses below are virtual addresses in
`nuttx_ap.bin` and `nuttx_bth.bin`. DLL offsets are file offsets. Part 3 §§3–4, Part 8 §§3–6 and Part 9 §4
describe the surrounding paths. Part 8C gives the stock core-start order and Part 9C covers neck calibration.

## Bind and open

- **PROVEN.** The AP is SMF master. The CPU 6 row at AP `0x1832a23c` names
  `smf_m55c0_m33c0`. The BTH client creates it at `0x2c0081bc`. The master bind at
  `0x1054f804/0x1054f14c` creates the AP endpoint and sends type 0 plus the little-endian ICS
  address `0x23c1d000`. BTH checks it at `0x2c0083ca–0x2c008400`. The AP waits up to
  one second for CPU 6's ready bit at `0x1054ddd8–0x1054de60`. CPU 6 marks itself ready after
  parsing its own local script at `0x2c00797c–0x2c007988` and `0x2c01b078`.
- **PROVEN.** The VAD bind at AP `0x105eb28c` matches the two literal quote bytes in
  `"rn-vadctrl-ap2bth-ept"`. BTH creates the endpoint at `0x2c051972`. The challenge sender
  at `0x2c051c14` waits up to 15 seconds for the endpoint. The AP's stock worker sends assistant
  switch selector 3 at `0x105e8b4a–0x105e8b94`, then opens `Vad:0`. The stream selection for
  that mode is the `0x18` branch at `0x108ae3cc–0x108ae3d0`. The `0x108ae3a0` call in
  the neighboring branch starts `0x62`. The AP's `smf.json` row is `0x18=[6,0,0x90,vad]`.
- **PROVEN.** The inner Add from AP `0x1056e864` is 32 bytes with CPU route 1 → 6, command
  `0x090`, counter at +4, ID `0x18` at +5, incremented sequence at +6 and zero flags.
  Bytes +8–23 are zero and +24–31 hold the padded row name. Remove from `0x1056ec98` is
  16 bytes, command `0x092`, a fresh counter, the same sequence and the name at +8.
  `0x1056e2f0/0x1056e3e4` consume the respective completion and bit 5 of +7 for success.
- **PROVEN.** BTH dispatch calls Add at `0x2c01bdf8` or Remove at `0x2c01bb50` through
  slots +0x30 and +0x34 of the table at `0x2c0ea1cc`. It passes the original request and
  the handler result to Response at `0x2c01c380–0x2c01c386`. Response `0x2c01511a`
  sets the response bit via `0x2c0152c2`, swaps the CPU nibbles and sets success in +7
  in place. The length stays 32 bytes for Add and 16 for Remove in this exchange.
- **Decision.** R8 registers the two consumers after the first-rung monitor sees `up`. NuttX
  retains unmatched announcements and replays them during `rpmsg_register_callback`. The AP
  offers ICS as it binds SMF. The first rung has already checked CPU 6 readiness. R8 allows
  15 seconds for both binds, five seconds for Add and one second for Remove. The stock's
  codec-ready wait at `0x1054e5a0` and related HiFi4 stream wait at `0x108ae616` add up to
  two seconds. The VAD caller starts asynchronously at `0x108ad708`. The live order of
  AddResponse, the challenge and the device request is unknown. The monitor keeps polling
  while Add is pending and logs the reply flags and elapsed time when it processes the reply.

## Licence and codec service during Add

- **PROVEN.** VAD control uses a 0x108-byte record with u16 command, u16 status, u32 used
  count, then 256 bytes of storage. BTH sends command 1 with four used bytes
  (`0x2c051c14`). AP `0x105eb36c` emits command 2, used 176, using the same factory
  licence and Classic address as the HiFi4 exchange. BTH copies 176 bytes and posts its own
  semaphore at `0x2c0519fe–0x2c051a56`. The DLL calls its wait import with −1 at
  file `+0xe3e–0xe4c`, selecting the untimed wait at `0x2c051b52`. The only additional
  auth command seen in 1.0.7.22 is BTH's command 4 with a four-byte status
  (`0x2c054464`, AP receive `0x1051786c`).
- **Decision.** The monitor queues receive timestamps and answers challenges with the
  existing D2 builder and the installed unit's AP factory data. During arm it enforces a
  one-second deadline for every challenge, including repeats. It keeps answering challenges
  after a refusal to release the BTH library's untimed wait, except after `auth-address`.
  The answer log carries length, status and elapsed time. Unknown VAD messages log the
  header fields only. The R8
  builder zero-fills the untouched fields, as in D2. **UNKNOWN.** Confirm on the unit that the
  BTH verifier accepts those fields on the first and repeated challenges.
- **PROVEN.** BTH `DmaSource::open` initializes its controller at source object +0xe0
  (`0x2c00b7b4–0x2c00b7cc`). The `codec2` selector branch at `0x2c00b980–0x2c00b988`
  stores 2 in that controller's +0x30 through `0x2c00ba56`. The separate local DMA peripheral
  is `0x61` from `0x2c00964c`. The wire device byte is the selector at controller +0x30,
  which `DmaCtrl::SetDevice` reads at `0x2c00c2c8` and `0x2c00c324`.
  `StreamServer::Device` at `0x2c01c6a0` builds a zeroed 24-byte `0x0f3`, with selector
  at +5, action at +6, and 16 config bytes at +8. Start's config includes rate at body +0,
  bits at +4, channels at +5 and map at +8. The graph for `0x18` specifies
  16000/16/2/0x30000. The stop branch at `0x2c00c31c–0x2c00c32c` passes a null config,
  so the zero body is transmitted.
- **PROVEN.** The AP's `smf_device_start` at `0x1054e7a4` dispatches by selector >> 1.
  `smf_device_start_intcodec` selects the codec2 method table initialized at
  `0x1054ea36–0x1054ea56`. On a failed device start `StreamClient::Device` at
  `0x1056f958–0x1056f97e` logs and returns false through `0x1056f946`. The enclosing
  dispatch at `0x1056e670–0x1056e674` consumes the message. Neither branch sends a reply.
  The stock codec wrapper unwinds its reference on failure at `0x1054e690/0x1054e748`.
- **LIKELY.** The first graph open takes the AP route. The graph gives CPU 1 as target and
  the BTH sender fills that route at `0x2c014fe6`. The DMA controller can fall back to
  `msvc/ldev/setdev` when parent dispatch fails at `0x2c00c2d0–0x2c00c314`.
  **UNKNOWN.** The first live Add's route, clock and bias transitions, and timing of the
  codec request relative to authorization and AddResponse need a stock or hardware trace.
- **Decision.** R8 accepts the capture selector, layout and four graph values above.
  The board's `audio_codec2_start()` currently returns `-ENOSYS`. R8 follows the stock
  no-reply path on service failure, reports `codec2-service` and disarms. A different
  selector or config reports `codec2-config`. Add success requires a matching reply, an
  answered challenge and a live codec2 reference. A graph that never makes the AP request
  expires at the Add deadline. The board log records the first four device headers with
  their decoded config, plus the first four rejected media and notification headers with
  up to 24 bytes of each packet.

## Events and close

- **PROVEN.** BTH `StreamServer::Notify` at `0x2c01c3c8` sends a zero-padded
  `0x88`-byte command `0x0ff` (`0x2c01c454–0x2c01c488`). Stream ID is +5 and subtype
  is +6. The body starts at +8, with sequence at body +0, used u16 at body +2 and payload
  at body +4. AP `StreamClient::Notify` at `0x1056e53c/0x1056e15c` moves the subtype
  to callback +4, ID to +5 and the value to +8. Callback family `0x10` is the BTH event
  handler at `0x108ad8f0`. Its English-only preference excludes 4 and 9 at
  `0x108ad92c–0x108ad938`. Values 3 and 8 are Hey RayNeo and fast English, and 6 is touch.
  R8 records all values, including the values the preference suppresses.
- **PROVEN.** The stock full close stops and closes media, then sends selectors 2 and 4
  at `0x105e8c6e–0x105e8ca0` and drops its frequency vote at `0x105e8ca4`. R8
  has no event-driven frequency vote.
- **Decision.** An arm refusal or unsolicited device stop while armed disarms once. R8
  sends Remove if Add was sent, sends selectors 2 and 4 if selector 3 was sent, and puts
  any outstanding codec2 reference. Verified stop follows when a live send fails or no
  successful matching Remove arrives within its second. Otherwise the core continues to
  serve the first rung. After disarm R8 counts and drops later keyword packets, with the
  licence exception above. A full event table counts further unseen values under `other`.
- **UNKNOWN.** The event sequence for three utterances, incidental detections, actual
  quiet current, shared bias during HiFi4 overlap and the fitted unit's power behavior
  need a hardware trial. The second rung consumes event reports and leaves pre-roll
  and the HiFi4 confirmation graph for the third rung.
