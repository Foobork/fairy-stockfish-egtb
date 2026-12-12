#pragma once

#include <cstdint>
#include <string>

#include "../position.h"

namespace atomic_tb {

class AtomicAtbdReader {
public:
    static void init(const std::string& paths);
    static void clear();
    static bool has_tables();
    static int max_cardinality();
    static bool probe(const Stockfish::Position& pos, int8_t& out_dtw);
};

} // namespace atomic_tb
