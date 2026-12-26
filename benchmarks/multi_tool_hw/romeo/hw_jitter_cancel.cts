initially {
    int H1_off = 1;
    int H1_per = 0;
    int H1_jit = 0;
    int H1_ready = 0;
    int H2_off = 1;
    int H2_per = 0;
    int H2_ready = 0;
    int L_ready = 1;
    int L_done = 0;
}

transition H1_offset_fire [1, 3] when (H1_off == 1) {
    H1_off = 0;
    H1_per = 1;
    H1_ready = H1_ready + 1;
}
transition H1_fire [20, 20] when (H1_per == 1) {
    H1_per = 1;
    H1_jit = H1_jit + 1;
}
transition H1_jitter [0, 2] when (H1_jit >= 1) {
    H1_jit = H1_jit - 1;
    H1_ready = H1_ready + 1;
}
transition H1_exec [2, 2] when (H1_ready >= 1) {
    H1_ready = H1_ready - 1;
}

transition H2_offset_fire [6, 6] when (H2_off == 1) {
    H2_off = 0;
    H2_per = 1;
    H2_ready = H2_ready + 1;
}
transition H2_fire [20, 20] when (H2_per == 1) {
    H2_per = 1;
    H2_ready = H2_ready + 1;
}
transition H2_exec [3, 3] when (H2_ready >= 1 && H1_ready == 0) {
    H2_ready = H2_ready - 1;
}

// Note: standard CTS when-guards reset L_exec clock on preemption by H1 and H2.
transition L_exec [6, 6] when (L_ready == 1 && H1_ready == 0 && H2_ready == 0) {
    L_ready = 0;
    L_done = 1;
}

check AF [0, 11] (L_done == 1)
check AF [0, 15] (L_done == 1)
check EF [0, 15] (L_done == 1)
graph
