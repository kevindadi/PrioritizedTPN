initially {
  int T00_ready = 1;
  int T01_ready = 0;
  int T01_req_1 = 0;
  int T01_hold_1 = 0;
  int T01_seg_2_done = 0;
  int T02_ready = 0;
  int T03_ready = 0;
  int T03_in_0 = 0;
  int T03_in_1 = 0;
  int T03_req_1 = 0;
  int T03_hold_1 = 0;
  int T03_seg_2_done = 0;
  int T04_ready = 0;
  int T05_ready = 0;
  int T06_ready = 0;
  int T07_ready = 0;
  int T08_ready = 0;
  int T09_ready = 0;
  int mutex0 = 1;
  int T00_per = 1;
  int T09_done = 0;
}

transition [priority=1000] T03_join [0, 0] when (T03_in_0 >= 1 and T03_in_1 >= 1) {
  T03_in_0 = T03_in_0 - 1;
  T03_in_1 = T03_in_1 - 1;
  T03_ready = min(1, T03_ready + 1);
}
transition [priority=10, speed=min(1, max(0, 1 - T01_ready - T01_hold_1 - T01_seg_2_done - T04_ready - T06_ready - T08_ready))] T00_exec [2, 2] when (T00_ready >= 1) {
  T00_ready = T00_ready - 1;
  T01_ready = min(1, T01_ready + 1);
  T02_ready = min(1, T02_ready + 1);
}
transition [priority=11, speed=min(1, max(0, 1 - T04_ready - T06_ready - T08_ready))] T01_exec_1 [1, 1] when (T01_ready >= 1) {
  T01_ready = T01_ready - 1;
  T01_req_1 = T01_req_1 + 1;
}
transition [priority=11] T01_acq_1 [0, 0] when (T01_req_1 >= 1 and mutex0 >= 1) {
  T01_req_1 = T01_req_1 - 1;
  mutex0 = mutex0 - 1;
  T01_hold_1 = T01_hold_1 + 1;
}
transition [priority=11, speed=min(1, max(0, 1 - T04_ready - T06_ready - T08_ready))] T01_exec_2 [2, 2] when (T01_hold_1 >= 1) {
  T01_hold_1 = T01_hold_1 - 1;
  T01_seg_2_done = T01_seg_2_done + 1;
  mutex0 = mutex0 + 1;
}
transition [priority=11, speed=min(1, max(0, 1 - T04_ready - T06_ready - T08_ready))] T01_exec_3 [1, 1] when (T01_seg_2_done >= 1) {
  T01_seg_2_done = T01_seg_2_done - 1;
  T03_in_0 = min(1, T03_in_0 + 1);
}
transition [priority=12, speed=min(1, max(0, 1 - T03_ready - T03_hold_1 - T03_seg_2_done - T05_ready - T07_ready - T09_ready))] T02_exec [3, 4] when (T02_ready >= 1) {
  T02_ready = T02_ready - 1;
  T03_in_1 = min(1, T03_in_1 + 1);
}
transition [priority=13, speed=min(1, max(0, 1 - T05_ready - T07_ready - T09_ready))] T03_exec_1 [1, 1] when (T03_ready >= 1) {
  T03_ready = T03_ready - 1;
  T03_req_1 = T03_req_1 + 1;
}
transition [priority=13] T03_acq_1 [0, 0] when (T03_req_1 >= 1 and mutex0 >= 1) {
  T03_req_1 = T03_req_1 - 1;
  mutex0 = mutex0 - 1;
  T03_hold_1 = T03_hold_1 + 1;
}
transition [priority=13, speed=min(1, max(0, 1 - T05_ready - T07_ready - T09_ready))] T03_exec_2 [2, 2] when (T03_hold_1 >= 1) {
  T03_hold_1 = T03_hold_1 - 1;
  T03_seg_2_done = T03_seg_2_done + 1;
  mutex0 = mutex0 + 1;
}
transition [priority=13, speed=min(1, max(0, 1 - T05_ready - T07_ready - T09_ready))] T03_exec_3 [1, 1] when (T03_seg_2_done >= 1) {
  T03_seg_2_done = T03_seg_2_done - 1;
  T04_ready = min(1, T04_ready + 1);
}
transition [priority=14, speed=min(1, max(0, 1 - T06_ready - T08_ready))] T04_exec [3, 3] when (T04_ready >= 1) {
  T04_ready = T04_ready - 1;
  T05_ready = min(1, T05_ready + 1);
}
transition [priority=15, speed=min(1, max(0, 1 - T07_ready - T09_ready))] T05_exec [4, 4] when (T05_ready >= 1) {
  T05_ready = T05_ready - 1;
  T06_ready = min(1, T06_ready + 1);
}
transition [priority=16, speed=min(1, max(0, 1 - T08_ready))] T06_exec [2, 2] when (T06_ready >= 1) {
  T06_ready = T06_ready - 1;
  T07_ready = min(1, T07_ready + 1);
}
transition [priority=17, speed=min(1, max(0, 1 - T09_ready))] T07_exec [3, 3] when (T07_ready >= 1) {
  T07_ready = T07_ready - 1;
  T08_ready = min(1, T08_ready + 1);
}
transition [priority=18, speed=1] T08_exec [4, 4] when (T08_ready >= 1) {
  T08_ready = T08_ready - 1;
  T09_ready = min(1, T09_ready + 1);
}
transition [priority=19, speed=1] T09_exec [2, 2] when (T09_ready >= 1) {
  T09_ready = T09_ready - 1;
  T09_done = 1;
}
transition T00_fire [60, 60] when (T00_per >= 1) {
  T00_per = 1;
  T00_ready = min(1, T00_ready + 1);
}
graph
