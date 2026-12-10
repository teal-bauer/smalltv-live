// Reads records "<expected:u32> <size:u32> <bytes...>" from stdin, decodes each with the firmware's decoder and
// writes "<ok:u8> <len:u32> <bytes...>" to stdout. Built with sanitizers by run_lz4_test.py.
#include <stdio.h>
#include <vector>
#include "../src/lz4_stream.h"

int main() {
  uint32_t header[2];
  while (fread(header, sizeof(header), 1, stdin) == 1) {
    std::vector<uint8_t> input(header[1]);
    if (header[1] && fread(input.data(), 1, header[1], stdin) != header[1]) return 2;
    std::vector<uint8_t> out(header[0] + 8, 0xEE);    // sentinel bytes catch writes past the end
    Lz4Stream decoder;
    decoder.begin(out.data(), header[0]);
    bool ok = true;
    for (uint8_t b : input) if (!(ok = decoder.feed(b))) break;
    ok = ok && decoder.complete();
    for (size_t i = header[0]; i < out.size(); i++) if (out[i] != 0xEE) return 3;
    const uint32_t len = ok ? header[0] : 0;
    fputc(ok, stdout);
    fwrite(&len, sizeof(len), 1, stdout);
    fwrite(out.data(), 1, len, stdout);
  }
  return 0;
}
