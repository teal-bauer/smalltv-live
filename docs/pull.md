# Pull mode

Normally a host connects to the TV. With pull mode the TV connects out instead, so it works on any network that can reach the endpoint.

The fingerprint comes from `openssl x509 -in cert.pem -noout -fingerprint -sha1`. Copy `firmware/src/pull_config.example.h` to `firmware/src/pull_config.h` and fill it in; the file is ignored by git because it holds the token. Without it the firmware builds without pull mode.

With nothing connected, the TV opens a TLS 1.2 connection to `PULL_HOST:PULL_PORT`, accepting the server only if its certificate has the SHA-1 fingerprint `PULL_CERT_FP` (an EC P-256 certificate; self-signed is fine, its name and dates are not checked). Pinning the bare public key with `setKnownKey` fails the key-exchange signature check on the ESP8266 core. It sends

    GET <PULL_PATH> HTTP/1.1
    Authorization: Bearer <PULL_TOKEN>

and treats `200` as the stream described in [protocol.md](protocol.md), sent over the same connection, with the `K` acknowledgements written back to it. `204` means the endpoint has nothing to show: the TV asks again after two seconds. Any other answer is retried after 15 seconds, and so is a failed connection. The TV keeps listening on port 7777, and a host that connects there takes over.

The server should send small TLS records (the TV's receive buffer is 1 KB) and prefer ChaCha20-Poly1305, which is much cheaper than AES on this chip. The status page shows the last answer after `pull:`.
