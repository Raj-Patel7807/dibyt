// libFuzzer entry point for the DFP/1 decoders (see protocol_fuzz.hpp).
// Build with clang: -DDIBYT_BUILD_FUZZERS=ON, then run: ./fuzz_protocol -max_total_time=60

#include <cstddef>
#include <cstdint>

#include "protocol_fuzz.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    dibyt::test::fuzz_protocol_input({data, size});
    return 0;
}
