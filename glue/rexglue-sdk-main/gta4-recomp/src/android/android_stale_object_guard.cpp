// sub_8296E480(owner r3, out r4) copies the world matrix of the object at
// owner+56 into out, following object->[4]->[12] to a type check and a
// skeleton query; with no object it writes an identity matrix instead. The
// title frees such objects on another thread while this one still holds the
// owner, a race the console's timing hid: the faster renderer exposes it as
// a crash on an unmapped page inside this function. When the object's
// pointer chain no longer leads to mapped memory, take the title's own
// no-object path rather than fault.
#include <android/log.h>

#include <atomic>
#include <cstdint>
#include <mutex>

#include <rex/cvar.h>
#include <rex/exception_handler.h>
#include <rex/runtime.h>
#include <rex/system/thread_state.h>

#include "gta4_init.h"

REXCVAR_DEFINE_BOOL(gta4_stale_object_guard, true, "GTA IV/Stability",
                    "Treat an object whose pointers lead to unmapped memory as absent in "
                    "sub_8296E480, sub_8296E310, sub_8297CE78, sub_82477E30, sub_8296C0C8, "
                    "sub_82977FC8, sub_8296E638 and sub_8296B0E8 instead of crashing");

namespace {

std::atomic<uint64_t> g_stale_objects{0};

// Recently confirmed readable 4 KB pages, valid while their heap's access
// epoch is unchanged (it reads 0 during a mutation and moves after it).
struct ReadablePage {
  const void* heap = nullptr;
  uint64_t epoch = 0;
  uint32_t page = UINT32_MAX;
};
thread_local ReadablePage t_readable_pages[16];
thread_local uint32_t t_readable_cursor = 0;

bool PageReadable(rex::memory::Memory* memory, uint32_t address) {
  auto* heap = memory->LookupHeap(address);
  if (!heap) return false;
  const uint64_t epoch = heap->access_epoch();
  const uint32_t page = address >> 12;
  for (const ReadablePage& cached : t_readable_pages) {
    if (cached.page == page && cached.heap == heap && cached.epoch == epoch && epoch) return true;
  }
  const uint32_t first = page << 12;
  using rex::memory::PageAccess;
  const auto access = heap->QueryRangeAccess(first, first + 0xFFF);
  const bool readable = access == PageAccess::kReadOnly || access == PageAccess::kReadWrite ||
                        access == PageAccess::kExecuteReadOnly ||
                        access == PageAccess::kExecuteReadWrite;
  if (readable && epoch) {
    t_readable_pages[t_readable_cursor++ % 16] = {heap, epoch, page};
  }
  return readable;
}

bool Readable(uint32_t address, uint32_t bytes) {
  if (!address || !bytes || uint64_t(address) + bytes > uint64_t(UINT32_MAX) + 1) return false;
  auto* runtime = rex::Runtime::instance();
  auto* memory = runtime ? runtime->memory() : nullptr;
  if (!memory) return false;
  const uint32_t end = uint32_t(uint64_t(address) + bytes - 1);
  if (!PageReadable(memory, address)) return false;
  return (end >> 12) == (address >> 12) || PageReadable(memory, end);
}

// An animation slot as sub_8296BDC0 and sub_8296C0C8 follow it: its own vtable
// (entry +40), an id (+8, 0xFFFF for none) and, with an id, [+4] -> [+12] ->
// object whose vtable entry +100 is called. 0 is an empty slot.
bool AnimationSlotUsable(uint8_t* base, uint32_t slot) {
  if (!slot) return true;
  if (!Readable(slot, 12)) return false;
  if (!Readable(REX_LOAD_U32(slot) + 40, 4)) return false;
  if (REX_LOAD_U16(slot + 8) == 0xFFFF) return true;
  const uint32_t block = REX_LOAD_U32(slot + 4);
  if (!Readable(block + 12, 4)) return false;
  const uint32_t object = REX_LOAD_U32(block + 12);
  if (!Readable(object, 4)) return false;
  return Readable(REX_LOAD_U32(object) + 100, 4);
}

// What sub_8296C0C8 reads: with owner +164 set it leaves at once, otherwise it
// uses the two slots at [owner +160] +52 and +56.
bool AnimationBlendUsable(uint8_t* base, uint32_t owner) {
  if (!Readable(owner + 160, 12)) return false;
  if (REX_LOAD_U8(owner + 164)) return true;
  const uint32_t model = REX_LOAD_U32(owner + 160);
  if (!Readable(model + 52, 64)) return false;
  return AnimationSlotUsable(base, REX_LOAD_U32(model + 52)) &&
         AnimationSlotUsable(base, REX_LOAD_U32(model + 56));
}

// What sub_82977FC8(out, key, sets) reads before it searches: the list at
// [sets +72] and, unless out is null, the list at [sets +80] and the id key +8.
bool AnimationLookupUsable(uint8_t* base, uint32_t out, uint32_t key, uint32_t sets) {
  if (!Readable(sets + 72, 12) || !Readable(REX_LOAD_U32(sets + 72), 6)) return false;
  if (!out) return true;
  return Readable(REX_LOAD_U32(sets + 80), 6) && Readable(key + 8, 2);
}

// An object's item list: [owner +1184] items of 176 bytes from owner +128, six
// at most (sub_8296E288 stops adding there). sub_8296E638 and sub_82477E30 loop
// over that count.
bool ItemCountUsable(uint8_t* base, uint32_t owner) {
  return Readable(owner + 1184, 4) && static_cast<int32_t>(REX_LOAD_U32(owner + 1184)) <= 6;
}

void CountSkip(const char* function) {
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count <= 8 || !(count % 1024)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp", "stale-object-guard: #%llu %s",
                        static_cast<unsigned long long>(count), function);
  }
}

// Logs the bad address and guest registers of a fault that no other handler
// claimed. It handles nothing: the crash goes on as before.
bool ReportCrashContext(rex::arch::Exception* ex, void*) {
  static std::atomic<int> reports{0};
  if (ex->code() != rex::arch::Exception::Code::kAccessViolation ||
      reports.fetch_add(1, std::memory_order_relaxed) >= 4) {
    return false;
  }
  auto* runtime = rex::Runtime::instance();
  auto* memory = runtime ? runtime->memory() : nullptr;
  const uint64_t membase = memory ? reinterpret_cast<uint64_t>(memory->virtual_membase()) : 0;
  const uint64_t address = ex->fault_address();
  const bool guest = membase && address - membase <= uint64_t(UINT32_MAX);
  __android_log_print(ANDROID_LOG_ERROR, "LibertyRecomp",
                      "crash-context: fault=%llx guest=%s%08llx",
                      static_cast<unsigned long long>(address), guest ? "" : "not-guest ",
                      static_cast<unsigned long long>(guest ? address - membase : 0));
  if (auto* state = rex::runtime::ThreadState::Get()) {
    const PPCContext& c = *state->context();
    // Registers the recompiler keeps in locals are not up to date here.
    __android_log_print(
        ANDROID_LOG_ERROR, "LibertyRecomp",
        "crash-context: lr=%08x r3=%08x r4=%08x r5=%08x r10=%08x r11=%08x r31=%08x",
        static_cast<uint32_t>(c.lr), c.r3.u32, c.r4.u32, c.r5.u32, c.r10.u32, c.r11.u32,
        c.r31.u32);
    const decltype(c.r0)* guest_registers[32] = {
        &c.r0,  &c.r1,  &c.r2,  &c.r3,  &c.r4,  &c.r5,  &c.r6,  &c.r7,
        &c.r8,  &c.r9,  &c.r10, &c.r11, &c.r12, &c.r13, &c.r14, &c.r15,
        &c.r16, &c.r17, &c.r18, &c.r19, &c.r20, &c.r21, &c.r22, &c.r23,
        &c.r24, &c.r25, &c.r26, &c.r27, &c.r28, &c.r29, &c.r30, &c.r31};
    for (int i = 0; i < 32; i += 8) {
      __android_log_print(ANDROID_LOG_ERROR, "LibertyRecomp",
                          "crash-context: guest r%d..r%d %08x %08x %08x %08x %08x %08x %08x %08x",
                          i, i + 7, guest_registers[i]->u32, guest_registers[i + 1]->u32,
                          guest_registers[i + 2]->u32, guest_registers[i + 3]->u32,
                          guest_registers[i + 4]->u32, guest_registers[i + 5]->u32,
                          guest_registers[i + 6]->u32, guest_registers[i + 7]->u32);
    }
  }
#if defined(__aarch64__)
  // The instruction that faulted and the processor's own registers: they name
  // the bad pointer even where the guest registers above are out of date.
  if (const auto* host = ex->thread_context()) {
    const auto* code = reinterpret_cast<const uint32_t*>(ex->pc());
    // Not the words before pc: pc may be the first word of a mapping.
    __android_log_print(ANDROID_LOG_ERROR, "LibertyRecomp",
                        "crash-context: pc=%llx instruction=%08x next=%08x",
                        static_cast<unsigned long long>(ex->pc()), code[0], code[1]);
    for (int i = 0; i < 31; i += 4) {
      __android_log_print(
          ANDROID_LOG_ERROR, "LibertyRecomp", "crash-context: x%d.. %llx %llx %llx %llx", i,
          static_cast<unsigned long long>(host->x[i]),
          static_cast<unsigned long long>(i + 1 < 31 ? host->x[i + 1] : 0),
          static_cast<unsigned long long>(i + 2 < 31 ? host->x[i + 2] : 0),
          static_cast<unsigned long long>(i + 3 < 31 ? host->x[i + 3] : 0));
    }
  }
#endif
  return false;
}

// Installed from a guarded function, so the runtime's own handlers come first
// and keep their faults.
void InstallCrashContextReport() {
  static std::once_flag once;
  std::call_once(once, [] { rex::arch::ExceptionHandler::Install(ReportCrashContext, nullptr); });
}

}  // namespace

// Both copy routines share one layout: owner+object_offset -> object (matrix
// at +16, link at +4), link+12 -> typed object (type byte at +4), owner+
// table_offset read for the skeleton query. Returns false (after writing the
// title's no-object identity) when that chain no longer leads to mapped
// memory; true when the original should run.
static bool GuardedMatrixCopy(PPCContext& ctx, uint8_t* base, uint32_t object_offset,
                       uint32_t table_offset, const char* name) {
  if (!REXCVAR_GET(gta4_stale_object_guard)) return true;
  const uint32_t owner = ctx.r3.u32;
  const uint32_t out = ctx.r4.u32;
  bool valid = Readable(owner + object_offset, 4) && Readable(owner + table_offset, 4) &&
               Readable(out, 64);
  const uint32_t object = valid ? REX_LOAD_U32(owner + object_offset) : 0;
  if (valid && object) {
    valid = Readable(object, 80);
    const uint32_t link = valid ? REX_LOAD_U32(object + 4) : 0;
    valid = valid && Readable(link + 12, 4);
    const uint32_t typed = valid ? REX_LOAD_U32(link + 12) : 0;
    valid = valid && Readable(typed + 4, 1);
  }
  if (valid) return true;
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count <= 8 || !(count % 1024)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu %s owner=%08X object=%08X out=%08X",
                        static_cast<unsigned long long>(count), name, owner, object, out);
  }
  if (Readable(out, 64)) {
    // The title's no-object path: identity rotation, zero translation, with
    // its 1.0/0.0 constants read from the same addresses (lis -32256).
    const uint32_t one = REX_LOAD_U32(0x82000000u + 3400);
    const uint32_t zero = REX_LOAD_U32(0x82000000u + 2612);
    const uint32_t layout[9][2] = {{0, one},  {4, zero},  {8, zero},  {16, zero}, {20, one},
                                   {24, zero}, {32, zero}, {36, zero}, {40, one}};
    for (const auto& [offset, bits] : layout) REX_STORE_U32(out + offset, bits);
    for (uint32_t offset = 48; offset < 64; offset += 4) REX_STORE_U32(out + offset, 0);
  }
  return false;
}

// sub_8297CE78 walks an object's child table (object+48+648+i*4) and reads the
// child's words at +100 and +108 straight away: the same freed-object race, a
// crash with the game standing still (2026-10-09). The edit that
// tools/apply_generated_patches.py makes in the generated code asks here and,
// for a child that no longer leads to mapped memory, takes the title's
// empty-table path.
extern "C" bool GTA4_StaleChildGuard(uint32_t child) {
  if (!REXCVAR_GET(gta4_stale_object_guard) || Readable(child + 100, 12)) return true;
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count <= 8 || !(count % 1024)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu sub_8297CE78 child=%08X",
                        static_cast<unsigned long long>(count), child);
  }
  return false;
}

extern "C" void sub_8296E480(PPCContext& ctx, uint8_t* base) {
  if (GuardedMatrixCopy(ctx, base, 56, 112, "sub_8296E480")) __imp__sub_8296E480(ctx, base);
}

// Same routine for the object at owner+52 (table at owner+104).
extern "C" void sub_8296E310(PPCContext& ctx, uint8_t* base) {
  if (GuardedMatrixCopy(ctx, base, 52, 104, "sub_8296E310")) __imp__sub_8296E310(ctx, base);
}

// sub_82477EF0 walks the title's global entity list every frame and calls
// sub_82477E30 for each entity's children (entity+652+i*4), the table
// sub_8297CE78 reads. A collision left small integers in it (child=00000B32,
// then 00000002, 2026-10-10): sub_8297CE78's guard took its empty path, and
// sub_82477E30 then faulted reading the child's +52. A child that does not
// lead to mapped memory is skipped; the next frame walks the table again.
extern "C" void sub_82477E30(PPCContext& ctx, uint8_t* base) {
  const uint32_t child = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_stale_object_guard) ||
      (Readable(child + 52, 8) && ItemCountUsable(base, child))) {
    __imp__sub_82477E30(ctx, base);
    return;
  }
  const uint64_t count = g_stale_objects.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count <= 8 || !(count % 1024)) {
    __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                        "stale-object-guard: #%llu sub_82477E30 child=%08X",
                        static_cast<unsigned long long>(count), child);
  }
}

// Entity update -> animation blend weights. On 2026-12-28 06:46 one thread
// faulted under this function and another inside sub_82977FC8 in the same
// millisecond, both on an object's animation data.
extern "C" void sub_8296C0C8(PPCContext& ctx, uint8_t* base) {
  InstallCrashContextReport();
  const uint32_t owner = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_stale_object_guard) || AnimationBlendUsable(base, owner)) {
    __imp__sub_8296C0C8(ctx, base);
    return;
  }
  CountSkip("sub_8296C0C8 bad animation slot");
  // The function clears this vector on every path.
  if (Readable(owner + 112, 16)) {
    for (uint32_t i = 0; i < 4; ++i) REX_STORE_U32(((owner + 112) & ~15u) + i * 4, 0);
  }
}

extern "C" void sub_82977FC8(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(gta4_stale_object_guard) ||
      AnimationLookupUsable(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32)) {
    __imp__sub_82977FC8(ctx, base);
    return;
  }
  CountSkip("sub_82977FC8 bad animation data");
  ctx.r3.u64 = 0;  // What the function returns for a null output.
}

// On 2026-12-30 07:33 a thread faulted in sub_8296B0E8, called for each list
// item by sub_8296E638. The likeliest reading is a count that was not a count.
extern "C" void sub_8296E638(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(gta4_stale_object_guard) || ItemCountUsable(base, ctx.r3.u32)) {
    __imp__sub_8296E638(ctx, base);
    return;
  }
  CountSkip("sub_8296E638 bad item count");
}

// One list item. Also covers an item pointer that is bad for another reason.
extern "C" void sub_8296B0E8(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(gta4_stale_object_guard) || Readable(ctx.r3.u32, 176)) {
    __imp__sub_8296B0E8(ctx, base);
    return;
  }
  CountSkip("sub_8296B0E8 bad item");
}
