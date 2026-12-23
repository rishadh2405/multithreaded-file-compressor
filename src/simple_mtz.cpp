// ============================================================
//  simple_mtz.cpp  -  Multithreaded file compressor (beginner version)
//
//  IDEA IN 3 STEPS:
//    1. Cut the file into small pieces called "blocks".
//    2. Let many threads compress different blocks at the same time.
//    3. Write the results to the output file in the ORIGINAL order.
//
//  Compression method used: RLE (Run Length Encoding)
//    "AAAAAAA"  ->  "7 x A"   (repeated bytes are stored as count + byte)
//
//  Build:  g++ -std=c++17 -O2 -pthread simple_mtz.cpp -o simple_mtz
//  Run:    ./simple_mtz compress   input.txt  packed.mtz  4
//          ./simple_mtz decompress packed.mtz restored.txt 4
//                                                          ^ number of threads
// ============================================================

#include <atomic>      
#include <chrono>      
#include <cstdint>     
#include <fstream>     
#include <iostream>    
#include <string>
#include <thread>      
#include <vector>      

using Bytes = std::vector<uint8_t>;   

const size_t BLOCK_SIZE = 64 * 1024;  
const uint8_t ESC = 0xFF;             // special marker byte meaning "a run follows"

// ------------------------------------------------------------
// STEP A: compress ONE block using RLE
// Rule: a run of 4 or more equal bytes becomes  [ESC][count][byte]
//       other bytes are copied as they are.
//       (the byte 0xFF itself is also written as a run, so it is not confused with ESC)
// ------------------------------------------------------------
Bytes compressBlock(const Bytes& in) {
    Bytes out;                                   
    size_t i = 0;                                
    while (i < in.size()) {
        uint8_t value = in[i];                   
        size_t run = 1;                          // how many times it repeats
        while (i + run < in.size() && in[i + run] == value && run < 255)
            run++;                               // count the repeats (max 255)

        if (run >= 4 || value == ESC) {          // long run (or the marker byte)
            out.push_back(ESC);                  
            out.push_back((uint8_t)run);         
            out.push_back(value);                
        } else {
            for (size_t k = 0; k < run; k++)     
                out.push_back(value);
        }
        i += run;                                
    }
    return out;
}

// ------------------------------------------------------------
// STEP B: decompress ONE block (reverse of the above)
// ------------------------------------------------------------
Bytes decompressBlock(const Bytes& in) {
    Bytes out;
    size_t i = 0;
    while (i < in.size()) {
        if (in[i] == ESC) {                      
            uint8_t count = in[i + 1];           // next byte = how many
            uint8_t value = in[i + 2];           // next byte = which byte
            for (int k = 0; k < count; k++)
                out.push_back(value);            
            i += 3;
        } else {
            out.push_back(in[i]);                
            i += 1;
        }
    }
    return out;
}

// ------------------------------------------------------------
// STEP C: the multithreading part
// Each thread repeatedly asks: "which block should I do next?"
// 'nextBlock' is atomic, so two threads never get the same number.
// Each thread writes its answer into its OWN slot results[i],
// so threads never touch the same memory -> no mutex needed.
// ------------------------------------------------------------
void runInParallel(const std::vector<Bytes>& inputs, std::vector<Bytes>& results,
                   bool compress, int numThreads) {
    std::atomic<size_t> nextBlock(0);            // shared counter, starts at 0

    // This small function is what every thread will run.
    auto worker = [&]() {
        while (true) {
            size_t i = nextBlock.fetch_add(1);   // take a number, add 1 (thread-safe)
            if (i >= inputs.size()) break;       // no blocks left -> thread finishes
            results[i] = compress ? compressBlock(inputs[i])
                                  : decompressBlock(inputs[i]);
        }
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < numThreads; t++)
        threads.emplace_back(worker);            
    for (auto& th : threads)
        th.join();                               // wait until ALL threads are done
}

// Small helpers to write/read a 4-byte number in a file
void writeNumber(std::ofstream& f, uint32_t v) { f.write((char*)&v, 4); }
uint32_t readNumber(std::ifstream& f) { uint32_t v = 0; f.read((char*)&v, 4); return v; }

// ------------------------------------------------------------
// COMPRESS A FILE
// Output format:  [number of blocks] then for each block: [size][data]
// ------------------------------------------------------------
void compressFile(const std::string& inPath, const std::string& outPath, int threads) {
    std::ifstream in(inPath, std::ios::binary);
    if (!in) { std::cerr << "Cannot open " << inPath << "\n"; return; }

    // 1. Read the file and cut it into blocks
    std::vector<Bytes> blocks;
    while (true) {
        Bytes block(BLOCK_SIZE);
        in.read((char*)block.data(), BLOCK_SIZE);
        size_t got = in.gcount();                
        if (got == 0) break;                     
        block.resize(got);                       // last block may be smaller
        blocks.push_back(block);
    }

    // 2. Compress all blocks using multiple threads
    std::vector<Bytes> results(blocks.size());
    runInParallel(blocks, results, true, threads);

    // 3. Write results IN ORDER (block 0, block 1, block 2 ...)
    std::ofstream out(outPath, std::ios::binary);
    writeNumber(out, (uint32_t)results.size());
    for (auto& r : results) {
        writeNumber(out, (uint32_t)r.size());    
        out.write((char*)r.data(), r.size());
    }
}

// ------------------------------------------------------------
// DECOMPRESS A FILE
// ------------------------------------------------------------
void decompressFile(const std::string& inPath, const std::string& outPath, int threads) {
    std::ifstream in(inPath, std::ios::binary);
    if (!in) { std::cerr << "Cannot open " << inPath << "\n"; return; }

    // 1. Read the compressed blocks
    uint32_t count = readNumber(in);
    std::vector<Bytes> blocks(count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t size = readNumber(in);
        blocks[i].resize(size);
        in.read((char*)blocks[i].data(), size);
    }

    // 2. Decompress all blocks using multiple threads
    std::vector<Bytes> results(count);
    runInParallel(blocks, results, false, threads);

    // 3. Write them back in the same order
    std::ofstream out(outPath, std::ios::binary);
    for (auto& r : results)
        out.write((char*)r.data(), r.size());
}

// ------------------------------------------------------------
// main: reads the command typed by the user
// ------------------------------------------------------------
int main(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "Usage: " << argv[0]
                  << " compress|decompress <input> <output> [threads]\n";
        return 1;
    }
    std::string mode = argv[1], inPath = argv[2], outPath = argv[3];
    int threads = (argc >= 5) ? std::stoi(argv[4]) : 4;   // default 4 threads

    auto start = std::chrono::steady_clock::now();        
    if (mode == "compress")        compressFile(inPath, outPath, threads);
    else if (mode == "decompress") decompressFile(inPath, outPath, threads);
    else { std::cerr << "Unknown mode\n"; return 1; }
    auto end = std::chrono::steady_clock::now();          

    std::chrono::duration<double> secs = end - start;
    std::cout << mode << " finished in " << secs.count() << " seconds using "
              << threads << " thread(s)\n";
    return 0;
}
