# PToPNer

A model checker for Priority Timed Petri Nets (PToPN) that verifies TCTL temporal properties on `.ppn` models.

## Build

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build
```

## Run

```bash
./build/ptopner verify examples/RT-System.ppn
./build/ptopner graph examples/RT-System.ppn
./build/ptopner verify examples/RT-System.ppn --json
```
