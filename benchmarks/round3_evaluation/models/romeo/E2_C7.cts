initially {
  int A_ready = 1;
  int B_ok_ready = 0;
  int B_bad_ready = 0;
  int H_off = 1;
  int H_per = 0;
  int H_ready = 0;
  int L_ready = 0;
  int L_done = 0;
}
transition [priority=10, speed=1] A_to_ok [1, 1] when (A_ready >= 1) { A_ready = 0; B_ok_ready = 1; }
transition [priority=10, speed=1] A_to_bad [1, 1] when (A_ready >= 1) { A_ready = 0; B_bad_ready = 1; }
transition [priority=5, speed=min(1, max(0, 1 - H_ready))] B_ok_exec [1, 1] when (B_ok_ready >= 1) { B_ok_ready = 0; L_ready = 1; }
transition [priority=5, speed=min(1, max(0, 1 - H_ready))] B_bad_exec [3, 3] when (B_bad_ready >= 1) { B_bad_ready = 0; L_ready = 1; }
transition H_offset_fire [5, 5] when (H_off >= 1) { H_off = 0; H_per = 1; H_ready = 1; }
transition H_fire [2, 2] when (H_per >= 1) { H_per = 1; H_ready = min(1, H_ready + 1); }
transition [priority=10, speed=1] H_exec [2, 2] when (H_ready >= 1) { H_ready = H_ready - 1; }
transition [priority=1, speed=min(1, max(0, 1 - H_ready - B_ok_ready - B_bad_ready - A_ready))] L_exec [2, 2] when (L_ready >= 1) { L_ready = 0; L_done = 1; }
check AF [0, 50] (L_done == 1)
check EF [0, 50] (L_done == 1)
graph
