#include "atomic_atbd.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "../syzygy/tbprobe.h"
#include "../uci.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace atomic_tb {

namespace {

constexpr size_t ATBD_HEADER_SIZE = 32;
constexpr size_t TOTAL_STATES_3P = 1ULL << 19; // 524,288
constexpr size_t TOTAL_STATES_4P = 1ULL << 25; // 33,554,432
constexpr size_t TOTAL_STATES_5P = 1ULL << 31; // 2,147,483,648

struct MappedAtbd {
    const int8_t* data = nullptr;
    size_t size = 0;
#ifdef _WIN32
    HANDLE file_handle = INVALID_HANDLE_VALUE;
    HANDLE map_handle = nullptr;
#else
    int fd = -1;
#endif

    void close() {
#ifdef _WIN32
        if (data) {
            UnmapViewOfFile(data);
            data = nullptr;
        }
        if (map_handle) {
            CloseHandle(map_handle);
            map_handle = nullptr;
        }
        if (file_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(file_handle);
            file_handle = INVALID_HANDLE_VALUE;
        }
#else
        if (data) {
            munmap(const_cast<int8_t*>(data), size);
            data = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
#endif
        size = 0;
    }
};

std::shared_mutex g_mutex;
std::unordered_map<uint32_t, std::string> g_file_paths;
std::unordered_map<uint32_t, MappedAtbd*> g_mapped;
int g_max_cardinality = 0;

inline uint8_t pt_to_order(Stockfish::PieceType pt) {
    switch (pt) {
        case Stockfish::QUEEN:  return 5;
        case Stockfish::ROOK:   return 4;
        case Stockfish::BISHOP: return 3;
        case Stockfish::KNIGHT: return 2;
        case Stockfish::PAWN:   return 1;
        default:                return 0;
    }
}

inline uint8_t char_to_order(char c) {
    switch (std::toupper(static_cast<unsigned char>(c))) {
        case 'Q': return 5;
        case 'R': return 4;
        case 'B': return 3;
        case 'N': return 2;
        case 'P': return 1;
        default:  return 0;
    }
}

// Canonical integer key for any 3-, 4-, or 5-piece Atomic tablebase.
// Layout: (total_non_king << 24) | (w_count << 20) | (w0 << 12) | (w1 << 8) | (w2 << 4) | b0
inline uint32_t make_table_key(uint8_t total_non_king, uint8_t w_count,
                               uint8_t w0, uint8_t w1, uint8_t w2, uint8_t b0) {
    return (static_cast<uint32_t>(total_non_king) << 24)
         | (static_cast<uint32_t>(w_count) << 20)
         | (static_cast<uint32_t>(w0) << 12)
         | (static_cast<uint32_t>(w1) << 8)
         | (static_cast<uint32_t>(w2) << 4)
         | static_cast<uint32_t>(b0);
}

bool parse_atbd_stem(const std::string& stem, uint32_t& out_key, int& out_pieces) {
    auto vpos = stem.find('v');
    if (vpos == std::string::npos || vpos == 0 || vpos + 1 >= stem.size())
        return false;
    std::string left = stem.substr(0, vpos);
    std::string right = stem.substr(vpos + 1);
    if (left[0] != 'K' || right[0] != 'K')
        return false;

    std::vector<uint8_t> lp, rp;
    for (size_t i = 1; i < left.size(); ++i) {
        uint8_t o = char_to_order(left[i]);
        if (o == 0) return false;
        lp.push_back(o);
    }
    for (size_t i = 1; i < right.size(); ++i) {
        uint8_t o = char_to_order(right[i]);
        if (o == 0) return false;
        rp.push_back(o);
    }

    std::sort(lp.begin(), lp.end(), std::greater<uint8_t>());
    std::sort(rp.begin(), rp.end(), std::greater<uint8_t>());

    size_t total_nk = lp.size() + rp.size();
    if (total_nk < 1 || total_nk > 3)
        return false;

    out_pieces = static_cast<int>(total_nk) + 2;

    if (lp.size() == 1 && rp.empty()) {
        out_key = make_table_key(1, 1, lp[0], 0, 0, 0);
        return true;
    }
    if (lp.size() == 2 && rp.empty()) {
        out_key = make_table_key(2, 2, lp[0], lp[1], 0, 0);
        return true;
    }
    if (lp.size() == 1 && rp.size() == 1) {
        out_key = make_table_key(2, 1, lp[0], 0, 0, rp[0]);
        return true;
    }
    if (lp.size() == 2 && rp.size() == 1) {
        out_key = make_table_key(3, 2, lp[0], lp[1], 0, rp[0]);
        return true;
    }
    if (lp.size() == 3 && rp.empty()) {
        out_key = make_table_key(3, 3, lp[0], lp[1], lp[2], 0);
        return true;
    }
    return false;
}

size_t expected_payload_size(uint32_t key) {
    uint8_t total_nk = static_cast<uint8_t>((key >> 24) & 0xFF);
    if (total_nk == 1) return TOTAL_STATES_3P;
    if (total_nk == 2) return TOTAL_STATES_4P;
    if (total_nk == 3) return TOTAL_STATES_5P;
    return 0;
}

MappedAtbd* open_mapped_file(const std::string& path, size_t min_size) {
    auto* m = new MappedAtbd();
#ifdef _WIN32
    m->file_handle = CreateFileA(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
        nullptr);
    if (m->file_handle == INVALID_HANDLE_VALUE) {
        delete m;
        return nullptr;
    }
    LARGE_INTEGER file_size;
    if (!GetFileSizeEx(m->file_handle, &file_size) || static_cast<size_t>(file_size.QuadPart) < min_size) {
        m->close();
        delete m;
        return nullptr;
    }
    m->size = static_cast<size_t>(file_size.QuadPart);
    m->map_handle = CreateFileMappingA(m->file_handle, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m->map_handle) {
        m->close();
        delete m;
        return nullptr;
    }
    void* view = MapViewOfFile(m->map_handle, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        m->close();
        delete m;
        return nullptr;
    }
    m->data = static_cast<const int8_t*>(view);
#else
    m->fd = ::open(path.c_str(), O_RDONLY);
    if (m->fd < 0) {
        delete m;
        return nullptr;
    }
    struct stat st;
    if (fstat(m->fd, &st) != 0 || static_cast<size_t>(st.st_size) < min_size) {
        m->close();
        delete m;
        return nullptr;
    }
    m->size = static_cast<size_t>(st.st_size);
    void* view = mmap(nullptr, m->size, PROT_READ, MAP_SHARED, m->fd, 0);
    if (view == MAP_FAILED) {
        m->close();
        delete m;
        return nullptr;
    }
    m->data = static_cast<const int8_t*>(view);
#endif
    if (m->data[0] != 'A' || m->data[1] != 'T' || m->data[2] != 'B' || m->data[3] != 'D') {
        m->close();
        delete m;
        return nullptr;
    }
    return m;
}

const int8_t* get_table_data(uint32_t key) {
    {
        std::shared_lock<std::shared_mutex> lock(g_mutex);
        auto it = g_mapped.find(key);
        if (it != g_mapped.end())
            return it->second ? it->second->data : nullptr;
        if (g_file_paths.find(key) == g_file_paths.end())
            return nullptr;
    }

    std::unique_lock<std::shared_mutex> lock(g_mutex);
    auto it = g_mapped.find(key);
    if (it != g_mapped.end())
        return it->second ? it->second->data : nullptr;

    auto pit = g_file_paths.find(key);
    if (pit == g_file_paths.end()) {
        g_mapped[key] = nullptr;
        return nullptr;
    }

    size_t min_size = ATBD_HEADER_SIZE + expected_payload_size(key);
    MappedAtbd* mapped = open_mapped_file(pit->second, min_size);
    g_mapped[key] = mapped;
    return mapped ? mapped->data : nullptr;
}

} // namespace

void AtomicAtbdReader::clear() {
    std::unique_lock<std::shared_mutex> lock(g_mutex);
    for (auto& kv : g_mapped) {
        if (kv.second) {
            kv.second->close();
            delete kv.second;
        }
    }
    g_mapped.clear();
    g_file_paths.clear();
    g_max_cardinality = 0;
}

void AtomicAtbdReader::init(const std::string& paths) {
    clear();
    if (paths.empty() || paths == "<empty>")
        return;

    std::unique_lock<std::shared_mutex> lock(g_mutex);

#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    std::stringstream ss(paths);
    std::string dir;
    while (std::getline(ss, dir, sep)) {
        if (dir.empty())
            continue;
        std::error_code ec;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec))
            continue;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec))
                continue;
            const auto& p = entry.path();
            if (p.extension() != ".atbd")
                continue;
            uint32_t key = 0;
            int pieces = 0;
            if (parse_atbd_stem(p.stem().string(), key, pieces)) {
                if (g_file_paths.find(key) == g_file_paths.end()) {
                    g_file_paths[key] = p.string();
                    if (pieces > g_max_cardinality)
                        g_max_cardinality = pieces;
                }
            }
        }
    }

    if (!g_file_paths.empty()) {
        if (Stockfish::Tablebases::MaxCardinality < g_max_cardinality)
            Stockfish::Tablebases::MaxCardinality = g_max_cardinality;
        using Stockfish::IO_LOCK;
        using Stockfish::IO_UNLOCK;
        sync_cout << "info string Found " << g_file_paths.size()
                  << " atomic .atbd tablebases (max " << g_max_cardinality
                  << " pieces)" << sync_endl;
    }
}

bool AtomicAtbdReader::has_tables() {
    return g_max_cardinality > 0;
}

int AtomicAtbdReader::max_cardinality() {
    return g_max_cardinality;
}

bool AtomicAtbdReader::probe(const Stockfish::Position& pos, int8_t& out_dtw) {
    using namespace Stockfish;

    if (g_max_cardinality == 0)
        return false;

    int total = pos.count<ALL_PIECES>();
    if (total < 3 || total > g_max_cardinality)
        return false;

    if (pos.ep_squares() != 0 || pos.can_castle(ANY_CASTLING))
        return false;

    if (pos.count<COMMONER>(WHITE) != 1 || pos.count<COMMONER>(BLACK) != 1)
        return false;

    int wk = static_cast<int>(pos.square<COMMONER>(WHITE));
    int bk = static_cast<int>(pos.square<COMMONER>(BLACK));

    uint8_t w_ord[3], b_ord[3];
    int w_sq[3], b_sq[3];
    int nw = 0, nb = 0;

    Bitboard wbb = pos.pieces(WHITE) ^ pos.pieces(WHITE, COMMONER);
    while (wbb) {
        Square s = pop_lsb(wbb);
        uint8_t ord = pt_to_order(type_of(pos.piece_on(s)));
        if (ord == 0 || nw >= 3) return false;
        w_ord[nw] = ord;
        w_sq[nw] = static_cast<int>(s);
        ++nw;
    }

    Bitboard bbb = pos.pieces(BLACK) ^ pos.pieces(BLACK, COMMONER);
    while (bbb) {
        Square s = pop_lsb(bbb);
        uint8_t ord = pt_to_order(type_of(pos.piece_on(s)));
        if (ord == 0 || nb >= 3) return false;
        b_ord[nb] = ord;
        b_sq[nb] = static_cast<int>(s);
        ++nb;
    }

    int total_nk = nw + nb;
    if (total_nk < 1 || total_nk > 3)
        return false;

    bool stm_black = (pos.side_to_move() == BLACK);
    uint32_t key = 0;
    size_t idx = 0;

    auto sort2 = [](uint8_t& o0, int& s0, uint8_t& o1, int& s1) {
        if (o0 < o1 || (o0 == o1 && s0 > s1)) {
            std::swap(o0, o1);
            std::swap(s0, s1);
        }
    };
    auto sort3 = [&](uint8_t* o, int* s) {
        sort2(o[0], s[0], o[1], s[1]);
        sort2(o[1], s[1], o[2], s[2]);
        sort2(o[0], s[0], o[1], s[1]);
    };

    if (total_nk == 1) {
        // 3-piece
        if (nw == 1) {
            // Single R, B, or N vs bare king is a theoretical draw in Atomic chess
            if (w_ord[0] == 4 || w_ord[0] == 3 || w_ord[0] == 2) {
                out_dtw = 0;
                return true;
            }
            key = make_table_key(1, 1, w_ord[0], 0, 0, 0);
            idx = (static_cast<size_t>(stm_black) << 18)
                | (static_cast<size_t>(wk) << 12)
                | (static_cast<size_t>(bk) << 6)
                | static_cast<size_t>(w_sq[0]);
        } else {
            if (b_ord[0] == 4 || b_ord[0] == 3 || b_ord[0] == 2) {
                out_dtw = 0;
                return true;
            }
            key = make_table_key(1, 1, b_ord[0], 0, 0, 0);
            size_t mir_turn = stm_black ? 0 : 1;
            idx = (mir_turn << 18)
                | (static_cast<size_t>(bk ^ 56) << 12)
                | (static_cast<size_t>(wk ^ 56) << 6)
                | static_cast<size_t>(b_sq[0] ^ 56);
        }
    } else if (total_nk == 2) {
        // 4-piece
        if (nw == 2) {
            sort2(w_ord[0], w_sq[0], w_ord[1], w_sq[1]);
            key = make_table_key(2, 2, w_ord[0], w_ord[1], 0, 0);
            idx = (static_cast<size_t>(stm_black) << 24)
                | (static_cast<size_t>(wk) << 18)
                | (static_cast<size_t>(bk) << 12)
                | (static_cast<size_t>(w_sq[0]) << 6)
                | static_cast<size_t>(w_sq[1]);
        } else if (nb == 2) {
            b_sq[0] ^= 56;
            b_sq[1] ^= 56;
            sort2(b_ord[0], b_sq[0], b_ord[1], b_sq[1]);
            key = make_table_key(2, 2, b_ord[0], b_ord[1], 0, 0);
            size_t mir_turn = stm_black ? 0 : 1;
            idx = (mir_turn << 24)
                | (static_cast<size_t>(bk ^ 56) << 18)
                | (static_cast<size_t>(wk ^ 56) << 12)
                | (static_cast<size_t>(b_sq[0]) << 6)
                | static_cast<size_t>(b_sq[1]);
        } else {
            // 2v2: KXvKY
            if (w_ord[0] >= b_ord[0]) {
                key = make_table_key(2, 1, w_ord[0], 0, 0, b_ord[0]);
                idx = (static_cast<size_t>(stm_black) << 24)
                    | (static_cast<size_t>(wk) << 18)
                    | (static_cast<size_t>(bk) << 12)
                    | (static_cast<size_t>(w_sq[0]) << 6)
                    | static_cast<size_t>(b_sq[0]);
            } else {
                key = make_table_key(2, 1, b_ord[0], 0, 0, w_ord[0]);
                size_t mir_turn = stm_black ? 0 : 1;
                idx = (mir_turn << 24)
                    | (static_cast<size_t>(bk ^ 56) << 18)
                    | (static_cast<size_t>(wk ^ 56) << 12)
                    | (static_cast<size_t>(b_sq[0] ^ 56) << 6)
                    | static_cast<size_t>(w_sq[0] ^ 56);
            }
        }
    } else {
        // 5-piece
        if (nw == 2 && nb == 1) {
            sort2(w_ord[0], w_sq[0], w_ord[1], w_sq[1]);
            key = make_table_key(3, 2, w_ord[0], w_ord[1], 0, b_ord[0]);
            size_t chunk = stm_black ? (64 + static_cast<size_t>(wk)) : static_cast<size_t>(wk);
            idx = (chunk << 24)
                | (static_cast<size_t>(bk) << 18)
                | (static_cast<size_t>(w_sq[0]) << 12)
                | (static_cast<size_t>(w_sq[1]) << 6)
                | static_cast<size_t>(b_sq[0]);
        } else if (nb == 2 && nw == 1) {
            b_sq[0] ^= 56;
            b_sq[1] ^= 56;
            sort2(b_ord[0], b_sq[0], b_ord[1], b_sq[1]);
            key = make_table_key(3, 2, b_ord[0], b_ord[1], 0, w_ord[0]);
            size_t mir_wk = static_cast<size_t>(bk ^ 56);
            size_t chunk = stm_black ? mir_wk : (64 + mir_wk);
            idx = (chunk << 24)
                | (static_cast<size_t>(wk ^ 56) << 18)
                | (static_cast<size_t>(b_sq[0]) << 12)
                | (static_cast<size_t>(b_sq[1]) << 6)
                | static_cast<size_t>(w_sq[0] ^ 56);
        } else if (nw == 3 && nb == 0) {
            sort3(w_ord, w_sq);
            key = make_table_key(3, 3, w_ord[0], w_ord[1], w_ord[2], 0);
            size_t chunk = stm_black ? (64 + static_cast<size_t>(wk)) : static_cast<size_t>(wk);
            idx = (chunk << 24)
                | (static_cast<size_t>(bk) << 18)
                | (static_cast<size_t>(w_sq[0]) << 12)
                | (static_cast<size_t>(w_sq[1]) << 6)
                | static_cast<size_t>(w_sq[2]);
        } else if (nb == 3 && nw == 0) {
            b_sq[0] ^= 56;
            b_sq[1] ^= 56;
            b_sq[2] ^= 56;
            sort3(b_ord, b_sq);
            key = make_table_key(3, 3, b_ord[0], b_ord[1], b_ord[2], 0);
            size_t mir_wk = static_cast<size_t>(bk ^ 56);
            size_t chunk = stm_black ? mir_wk : (64 + mir_wk);
            idx = (chunk << 24)
                | (static_cast<size_t>(wk ^ 56) << 18)
                | (static_cast<size_t>(b_sq[0]) << 12)
                | (static_cast<size_t>(b_sq[1]) << 6)
                | static_cast<size_t>(b_sq[2]);
        } else {
            return false;
        }
    }

    const int8_t* data = get_table_data(key);
    if (!data)
        return false;

    int8_t val = data[ATBD_HEADER_SIZE + idx];
    if (val == -128)
        return false;

    out_dtw = val;
    return true;
}

} // namespace atomic_tb
