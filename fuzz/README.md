# Fuzzing

```bash
cmake -S . -B build-fuzz -DMOBS_BUILD_FUZZ=ON -DMOBS_BUILD_TESTS=OFF \
      -DCMAKE_CXX_COMPILER="$(brew --prefix llvm)/bin/clang++"      # Linux: clang++
cmake --build build-fuzz --parallel --target fuzz_query fuzz_wal fuzz_segment
mkdir -p /tmp/new && ./build-fuzz/fuzz/fuzz_segment -max_total_time=60 /tmp/new fuzz/corpus/segment
```

`fuzz_query` also checks that index and full scan give the same rows. `fuzz_wal` and
`fuzz_segment` are built without checksum verification, otherwise almost every input would
stop there.
