// Optional diagnostic include for frame_time.cpp only. Build with
// PGR4_TIME_TRACE and set PGR4_TIME_LOG to the output file before launch.
// Sample the last arguments per effect, never guest memory or code.
const char* logPath = std::getenv("PGR4_TIME_LOG");
FILE* logFile = logPath ? std::fopen(logPath, "w") : nullptr;
void Record(const Fix& fix, double input, double output) {
  if (!logFile) return;
  fix.calls.fetch_add(1, std::memory_order_relaxed);
  fix.in.store(float(input), std::memory_order_relaxed);
  fix.out.store(float(output), std::memory_order_relaxed);
}

void Log(double elapsed) {
  if (!logFile) return;
  static unsigned frame;
  std::fprintf(logFile, "%u %.8g %u", ++frame, elapsed, nativeRate.load() ? 2 : 1);
  for (auto fix : {&fixes.keys, &fixes.spinner, &fixes.look, &fixes.head, &fixes.chase,
                   &fixes.shake, &fixes.zoom, &fixes.photo, &fixes.exhaust, &fixes.blur,
                   &fixes.musicIn, &fixes.musicOut, &fixes.stop, &fixes.crowd,
                   &fixes.sound, &fixes.ragdoll, &fixes.acceleration}) {
    if (auto n = fix->calls.exchange(0))
      std::fprintf(logFile, " %s=%u,%.9g,%.9g", fix->name, n, fix->in.load(), fix->out.load());
  }
  std::fputc('\n', logFile);
  if (frame % 30 == 0) std::fflush(logFile);
}
