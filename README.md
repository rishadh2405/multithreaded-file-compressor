# Multithreaded File Compressor (C++17)

A command-line tool that compresses files faster by splitting them into blocks
and compressing the blocks in parallel on multiple CPU cores.

## Two versions
| Version | File | Algorithm | Highlights |
|---|---|---|---|
| Simple | `src/simple_mtz.cpp` | RLE | `std::thread`, atomic work counter, ordered output |
| Advanced | `src/mtz_advanced.cpp` | LZSS | custom thread pool, futures, CRC32 integrity check, bounded memory |

## Build
```bash
make            # builds both
```
or manually:
```bash
g++ -std=c++17 -O2 -pthread src/simple_mtz.cpp -o simple_mtz
```

## Usage
```bash
# simple version: last argument = number of threads
./simple_mtz compress   input.txt packed.mtz 4
./simple_mtz decompress packed.mtz restored.txt 4

# advanced version
./mtz_advanced compress   input.txt packed.mtz -t 8 -b 256
./mtz_advanced decompress packed.mtz restored.txt -t 8
```

## How it works
1. Read the file and cut it into fixed-size blocks.
2. Worker threads take blocks and compress them independently
   (no shared data, so no locks are needed in the hot path).
3. Results are written in original order, so output is identical for any thread count.
4. Decompression reverses the same steps.

## Concepts used
Multithreading, thread pool, mutex / condition variable, `std::atomic`,
`std::future` / `packaged_task`, RAII, lambdas, binary file I/O, CRC32,
LZSS and RLE compression.

## Limitations / future work
- Simple version loads the whole file into memory (advanced version does not).
- Add Huffman coding after LZSS for better ratio.
- Add unit tests and a CMake build.

## Example check
```bash
./simple_mtz compress big.txt big.mtz 4
./simple_mtz decompress big.mtz big.out 4
cmp big.txt big.out && echo "Identical!"
```
## Benchmark

Tested on a 113 MB repetitive text file (Windows, 8 threads available).

| Threads | Compress time |
|---|---|
| 1 | 0.89 s |
| 8 | 0.38 s |

- About 2.3x faster with 8 threads than with 1.
- Size reduced from 113.4 MB to 13.6 MB (about 12% of the original).
- Output is byte-identical for any thread count, and decompression restores the original exactly.
- The simple RLE version showed a smaller gain (about 1.4x) because disk I/O dominates its runtime.