initially {
    int A_per = 1;
    int A_ready = 1;
    int A_to_B_buf = 0;
    int B_ready = 0;
    int F_ready = 1;
    int F_done = 0;
    int A_done = 0;
}
transition A_fire [20, 20] when (A_per == 1) {
    A_per = 1;
    A_ready = A_ready + 1;
    A_done = 0;
}
transition A_exec [4, 6] when (A_ready >= 1 && B_ready == 0 && F_ready == 0) {
    A_ready = A_ready - 1;
    A_to_B_buf = A_to_B_buf + 1;
    A_done = 1;
}
transition A_to_B [1, 1] when (A_to_B_buf >= 1) {
    A_to_B_buf = A_to_B_buf - 1;
    B_ready = B_ready + 1;
}
transition B_exec [2, 3] when (B_ready >= 1) {
    B_ready = B_ready - 1;
}
transition F_exec [2, 10] when (F_ready == 1 && B_ready == 0) {
    F_ready = 0;
    F_done = 1;
}
check AF [0, 10] (F_done == 1)
check AF [0, 16] (A_done == 1)
check AF [0, 15] (A_done == 1)
check EF [0, 4] (A_done == 1)
graph
