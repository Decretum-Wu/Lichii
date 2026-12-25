typedef unsigned long long u64; typedef unsigned int u32;
static u32 SetHeap(u64* out, u64 size) {
  register u64 x0 __asm__("x0"); register u64 x1 __asm__("x1") = size;
  __asm__ volatile("svc #1" : "=r"(x0), "+r"(x1) : : "x2","x3","x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory");
  *out = x1; return (u32)x0;
}
static void Sleep(u64 ns) { register u64 x0 __asm__("x0") = ns; __asm__ volatile("svc #0x0b" : "+r"(x0) : : "x1","x2","x3","x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory"); }
void guest_main(volatile u64* r) {
  u64 base = 0, held = 0;
  Sleep(5000000000ull);
  for (u64 size = 0x10000000; size <= 0xC0000000ull; size += 0x10000000) {
    r[0] = SetHeap(&base, size); if (r[0]) break;
    for (u64 o = held; o < size; o += 4096) *(volatile u64*)(base + o) = o;
    held = size; r[1] = held; Sleep(300000000);
  }
  for (;;) Sleep(1000000000);
}
