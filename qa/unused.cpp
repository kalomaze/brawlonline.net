// The pad unit tests do not boot a game. Abort if they ever try to read guest memory.
#include <cstdlib>
#include "BrawlOnline/Rollback/InputEquivalence.h"
#include "Common/Hash.h"
const u8* Gprb::Guest::Ptr(u32, u32) const { std::abort(); }
std::optional<u32> Gprb::Guest::U32(u32) const { std::abort(); }
u32 Common::ComputeCRC32(const u8*, size_t) { std::abort(); }
