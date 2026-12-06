initially {
  int A_ready = 1;
  int B_ready = 0;
  int F_ready = 1;
  int A_per = 1;
  int A_to_B_buf = 0;
  int F_done = 0;
}

transition [priority=97] A_exec [4, 6] when (A_ready >= 1 and B_ready == 0) {
  A_ready = A_ready - 1;
  A_to_B_buf = min(1, A_to_B_buf + 1);
}
transition [priority=98] B_exec [2, 3] when (B_ready >= 1) {
  B_ready = B_ready - 1;
}
transition [priority=96] F_exec [12, 14] when (F_ready >= 1 and A_ready == 0 and B_ready == 0) {
  F_ready = F_ready - 1;
  F_done = 1;
}
transition A_to_B [1, 1] when (A_to_B_buf >= 1) {
  A_to_B_buf = A_to_B_buf - 1;
  B_ready = min(1, B_ready + 1);
}
transition A_fire [20, 20] when (A_per >= 1) {
  A_per = 1;
  A_ready = min(1, A_ready + 1);
}
graph
