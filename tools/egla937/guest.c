typedef unsigned long long u64; typedef unsigned int u32;
struct Report { u64 step, steps, cycles; u64 done, cycle, reached, result, bad_zero, bad_data, first_ticks, again_ticks, heap_ticks, worst_heap_ticks, frequency; };
static inline u64 Ticks(void) { u64 v; __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v)); return v; }
static u32 SetHeap(u64* out, u64 size) {
  register u64 x0 __asm__("x0"); register u64 x1 __asm__("x1") = size;
  __asm__ volatile("svc #1" : "=r"(x0), "+r"(x1) : : "x2","x3","x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory");
  *out = x1; return (u32)x0;
}
void guest_main(volatile struct Report* r) {
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(r->frequency));
  u64 base = 0, held = 0;
  for (u64 c = 0; c < r->cycles; ++c) {
    held = 0;
    for (u64 i = 1; i <= r->steps; ++i) {
      u64 t = Ticks(); u32 result = SetHeap(&base, i * r->step); t = Ticks() - t;
      r->heap_ticks += t; if (t > r->worst_heap_ticks) r->worst_heap_ticks = t;
      if (result) { r->result = result; break; }
      t = Ticks();
      for (u64 o = held; o < i * r->step; o += 4096) { volatile u64* p = (volatile u64*)(base + o); if (*p) r->bad_zero++; *p = o ^ (c << 56) ^ 0x5a5a; }
      t = Ticks() - t; if (c == 0) r->first_ticks += t; else r->again_ticks += t;
      held = i * r->step; if (held > r->reached) r->reached = held;
    }
    for (u64 o = 0; o < held; o += 4096) if (*(volatile u64*)(base + o) != (o ^ (c << 56) ^ 0x5a5a)) r->bad_data++;
    r->cycle = c + 1;
    if (r->result) break;
    SetHeap(&base, 0);
  }
  r->done = 1;
}
