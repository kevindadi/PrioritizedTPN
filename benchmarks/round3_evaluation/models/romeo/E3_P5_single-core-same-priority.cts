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

transition [priority=50, speed=1] A_exec [8, 8] when (A_ready >= 1) {
  A_ready = A_ready - 1;
  B_ready = min(1, B_ready + 1);
}
transition [priority=50, speed=1] B_exec [5, 5] when (B_ready >= 1) {
  B_ready = B_ready - 1;
  C_ready = min(1, C_ready + 1);
}
transition [priority=50, speed=1] C_exec [8, 8] when (C_ready >= 1) {
  C_ready = C_ready - 1;
  C_done = 1;
}
transition [priority=50, speed=1] D_exec [8, 8] when (D_ready >= 1) {
  D_ready = D_ready - 1;
  E_ready = min(1, E_ready + 1);
  F_ready = min(1, F_ready + 1);
}
transition [priority=50, speed=1] E_exec [28, 28] when (E_ready >= 1) {
  E_ready = E_ready - 1;
  C_ready = min(1, C_ready + 1);
}
transition [priority=50, speed=1] F_exec [3, 3] when (F_ready >= 1) {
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
