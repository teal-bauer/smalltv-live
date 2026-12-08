// Copy to pull_config.h (ignored by git) to make the TV pull its stream from an endpoint instead of
// waiting for a host. See docs/pull.md.
#pragma once
#define PULL_HOST "example.org"
#define PULL_PORT 7779
#define PULL_PATH "/geektv/stream"
#define PULL_TOKEN "replace-with-at-least-32-random-characters"
// SHA-1 fingerprint of the endpoint certificate (EC P-256, self-signed is fine), as hex pairs
#define PULL_CERT_FP "00 11 22 33 44 55 66 77 88 99 aa bb cc dd ee ff 00 11 22 33"
