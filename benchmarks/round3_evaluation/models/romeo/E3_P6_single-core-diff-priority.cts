initially {
  int A_ready = 0;
  int B_ready = 0;
  int C_ready = 0;
  int D_ready = 0;
  int E_ready = 0;
  int F_ready = 0;
  int A_per = 1;
  int D_per = 1;
  int F_done = 0;
  int C_done = 0;
}

transition [priority=96, speed=min(1, max(0, 1 - B_ready - C_ready - D_ready - E_ready))] A_exec [8, 8] when (A_ready >= 1) {
  A_ready = A_ready - 1;
  B_ready = min(1, B_ready + 1);
}
transition [priority=97, speed=min(1, max(0, 1 - C_ready - D_ready - E_ready))] B_exec [5, 5] when (B_ready >= 1) {
  B_ready = B_ready - 1;
  C_ready = min(1, C_ready + 1);
}
transition [priority=98, speed=min(1, max(0, 1 - D_ready - E_ready))] C_exec [8, 8] when (C_ready >= 1) {
  C_ready = C_ready - 1;
  C_done = 1;
}
transition [priority=99, speed=min(1, max(0, 1 - E_ready))] D_exec [8, 8] when (D_ready >= 1) {
  D_ready = D_ready - 1;
  E_ready = min(1, E_ready + 1);
  F_ready = min(1, F_ready + 1);
}
transition [priority=100, speed=1] E_exec [28, 28] when (E_ready >= 1) {
  E_ready = E_ready - 1;
  C_ready = min(1, C_ready + 1);
}
transition [priority=95, speed=min(1, max(0, 1 - A_ready - B_ready - C_ready - D_ready - E_ready))] F_exec [3, 3] when (F_ready >= 1) {
  F_ready = F_ready - 1;
  F_done = 1;
}
transition A_fire [100, 100] when (A_per >= 1) {
  A_per = 1;
  A_ready = min(1, A_ready + 1);
}
transition D_fire [50, 50] when (D_per >= 1) {
  D_per = 1;
  D_ready = min(1, D_ready + 1);
}
graph
