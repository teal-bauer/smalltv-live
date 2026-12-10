# Pull mode

Normally a host connects to the TV. With pull mode the TV connects out instead, so it works on any network that can reach the endpoint.

The fingerprint comes from `openssl x509 -in cert.pem -noout -fingerprint -sha1`. Copy `firmware/src/pull_config.example.h` to `firmware/src/pull_config.h` and fill it in; the file is ignored by git because it holds the token. Without it the firmware builds without pull mode.

With nothing connected, the TV opens a TLS 1.2 connection to `PULL_HOST:PULL_PORT`, accepting the server only if its certificate has the SHA-1 fingerprint `PULL_CERT_FP` (an EC P-256 certificate; self-signed is fine, its name and dates are not checked). Pinning the bare public key with `setKnownKey` fails the key-exchange signature check on the ESP8266 core. It sends

    GET <PULL_PATH> HTTP/1.1
    Authorization: Bearer <PULL_TOKEN>

and treats `200` as the stream described in [protocol.md](protocol.md), sent over the same connection, with the `K` acknowledgements written back to it. `204` means the endpoint has nothing to show: the TV asks again after two seconds. Any other answer is retried after 15 seconds, and so is a failed connection. The TV keeps listening on port 7777, and a host that connects there takes over.

The server should send small TLS records (the TV's receive buffer is 1 KB) and prefer ChaCha20-Poly1305, which is much cheaper than AES on this chip. The status page shows the last answer after `pull:`.

## Tuning

The endpoint can change four settings with an `X-Tune: rx=4096 tx=512 suite=0 iters=64` response header (also on `204`): the TLS receive and send buffer sizes, the one cipher suite offered (`0` ChaCha20-Poly1305, `1` AES-128-GCM), and how many reads one `loop()` pass may do. A change makes the TV reconnect at once. Settings last until the next restart, and keys that are left out keep their current value. The sender's `--serve-tune-file` sends the file's content this way and uses its `chunk=` value as the TLS write size.

Measured on a unit at 24 ms round trip and on the same LAN, with the animation the sender renders (about 25 KB per frame): buffer sizes, write sizes and `iters` made no difference (10 to 11.5 frames per second at home), AES-128-GCM was slower (7 to 8), and over a 24 ms internet path the receiver's TCP window limited throughput to 6 to 7 frames per second. Software crypto on the chip is the limit, so the defaults stay.

## Compressed rectangles

The TV announces `X-Caps: lz4` in its request. A sender that understands it can send changed pixels as `Z` messages ([protocol.md](protocol.md)): LZ4 blocks of at most 2400 pixel bytes, decoded in a fixed 2.4 KB buffer by `firmware/src/lz4_stream.h`. On the test animation this cut a frame from about 26 KB to 6 KB, which matters when Wi-Fi is the limit (the uncompressed stream managed 3 to 4 frames per second at -70 dBm, the compressed one 12 to 14). `firmware/test/run_lz4_test.py` checks the decoder against the reference compressor and fuzzes it under sanitizers.
