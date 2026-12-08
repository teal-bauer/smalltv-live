// Copy to pull_config.h (ignored by git) to make the TV pull its stream from an endpoint instead of
// waiting for a host. See docs/pull.md.
#pragma once
#define PULL_HOST "example.org"
#define PULL_PORT 7779
#define PULL_PATH "/geektv/stream"
#define PULL_TOKEN "replace-with-at-least-32-random-characters"
// Public key of the endpoint's certificate (EC P-256). The certificate itself is not checked.
#define PULL_KEY_PEM "-----BEGIN PUBLIC KEY-----\n...\n-----END PUBLIC KEY-----\n"
