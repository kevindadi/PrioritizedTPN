initially {
  int H_ready = 1;
  int L_ready = 1;
  int H_per = 1;
  int L_done = 0;
}

transition [priority=10, speed=1] H_exec [2, 2] when (H_ready >= 1) {
  H_ready = H_ready - 1;
}
transition [priority=1, speed=min(1, max(0, 1 - H_ready))] L_exec [2, 2] when (L_ready >= 1) {
  L_ready = L_ready - 1;
  L_done = 1;
}
transition H_fire [2, 2] when (H_per >= 1) {
  H_per = 1;
  H_ready = min(1, H_ready + 1);
}

check AF [0, 50] (L_done == 1)
check EF (H_ready >= 0)
graph
