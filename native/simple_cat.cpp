// SPDX-License-Identifier: GPL-3.0-or-later
// Собственный поиск Simple Cat. vendor/chess.hpp отвечает только за правила.
#include "vendor/chess.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define SC_API extern "C" __declspec(dllexport)
#else
#define SC_API extern "C" __attribute__((visibility("default")))
#endif

namespace simplecat {
using namespace chess;
using Clock = std::chrono::steady_clock;
constexpr int MATE = 30000, MATE_THRESHOLD = 29000, INF = 32000, MAX_PLY = 96;
constexpr int EXACT = 0, LOWER = 1, UPPER = 2;
constexpr int MG[] = {100, 325, 340, 500, 975, 0};
constexpr int EG[] = {120, 305, 325, 525, 950, 0};
constexpr int PHASE[] = {0, 1, 1, 2, 4, 0};
using StopCallback = int (*)();
using InfoCallback = void (*)(const char*);

uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

struct Tables {
    int mg[6][64]{}, eg[6][64]{};
    uint64_t files[8]{}, passed[2][64]{};
    Tables() {
        for (int sq = 0; sq < 64; ++sq) {
            int f = sq % 8, r = sq / 8;
            double center = 7 - (std::abs(2*f-7) + std::abs(2*r-7))/2.0;
            mg[0][sq] = int(r*7 + center*5); eg[0][sq] = int(r*12 + center*3);
            mg[1][sq] = int(center*14 - (r == 0 ? 12 : 0)); eg[1][sq] = int(center*10);
            mg[2][sq] = int(center*7 + r*2); eg[2][sq] = int(center*7);
            mg[3][sq] = (r == 6 ? 20 : 0) + int(center*2); eg[3][sq] = int(center*4);
            mg[4][sq] = int(center*3 - r*2); eg[4][sq] = int(center*6);
            mg[5][sq] = ((r == 0 && (f == 1 || f == 2 || f == 6)) ? 28 : 0) - int(center*10 + r*8);
            eg[5][sq] = int(center*14);
            files[f] |= 1ULL << sq;
            for (int other = 0; other < 64; ++other) {
                if (std::abs(other%8 - f) > 1) continue;
                if (other/8 > r) passed[0][sq] |= 1ULL << other;
                if (other/8 < r) passed[1][sq] |= 1ULL << other;
            }
        }
    }
};
const Tables tables;

int popcount(uint64_t b) { return Bitboard(b).count(); }

bool insufficient(const Board& board) {
    if (board.pieces(PieceType::PAWN) || board.pieces(PieceType::ROOK) || board.pieces(PieceType::QUEEN)) return false;
    if (board.pieces(PieceType::KNIGHT)) return board.occ().count() == 3;
    auto bishops = board.pieces(PieceType::BISHOP);
    if (!bishops) return true;
    int color = -1;
    while (bishops) {
        int square = bishops.pop(), current = (square%8 + square/8) % 2;
        if (color != -1 && current != color) return false;
        color = current;
    }
    return true;
}

// Те же позиционные признаки и веса, что в evaluation.py.
int evaluate(const Board& board) {
    int mg = 0, eg = 0, phase = 0;
    for (int ci = 0; ci < 2; ++ci) {
        Color color(ci);
        auto own = board.us(color);
        uint64_t enemy = board.us(~color).getBits();
        uint64_t pawns = board.pieces(PieceType::PAWN, color).getBits();
        uint64_t enemy_pawns = board.pieces(PieceType::PAWN, ~color).getBits();
        int cmg = 0, ceg = 0;
        for (int pt = 0; pt < 6; ++pt) {
            auto pieces = board.pieces(PieceType(static_cast<PieceType::underlying>(pt)), color);
            int count = pieces.count();
            phase += PHASE[pt]*count; cmg += MG[pt]*count; ceg += EG[pt]*count;
            if (pt == 2 && count >= 2) { cmg += 30; ceg += 45; }
            while (pieces) {
                Square sq = pieces.pop();
                int s = sq.index(), relative = ci == 0 ? s : s ^ 56;
                cmg += tables.mg[pt][relative]; ceg += tables.eg[pt][relative];
                if (pt >= 1 && pt <= 4) {
                    Bitboard a = pt == 1 ? attacks::knight(sq) : pt == 2 ? attacks::bishop(sq, board.occ())
                                 : pt == 3 ? attacks::rook(sq, board.occ()) : attacks::queen(sq, board.occ());
                    int mobility = (a & ~own).count();
                    cmg += mobility * (pt <= 2 ? 4 : 2); ceg += mobility*3;
                }
                if (pt == 1 && relative/8 >= 3 && relative/8 <= 5
                        && (pawns & attacks::pawn(~color, sq).getBits())
                        && !(enemy_pawns & tables.passed[ci][s] & ~tables.files[s%8])) {
                    cmg += 22; ceg += 10;
                }
                if (pt == 3 && !(pawns & tables.files[s%8])) {
                    cmg += enemy_pawns & tables.files[s%8] ? 12 : 25; ceg += 10;
                }
                if (pt == 0) {
                    int f = s%8, r = relative/8;
                    uint64_t adjacent = (f ? tables.files[f-1] : 0) | (f < 7 ? tables.files[f+1] : 0);
                    if (!(pawns & adjacent)) { cmg -= 14; ceg -= 12; }
                    if (!(enemy_pawns & tables.passed[ci][s])) {
                        cmg += r*r*2; ceg += r*r*5;
                        if (pawns & attacks::pawn(~color, sq).getBits()) {
                            cmg += r*3; ceg += r*6;
                        }
                        if (r < 7 && (enemy & (1ULL << (s + (ci == 0 ? 8 : -8))))) ceg -= r*4;
                    }
                }
            }
        }
        for (int f = 0; f < 8; ++f) {
            int doubled = std::max(0, popcount(pawns & tables.files[f])-1);
            cmg -= doubled*14; ceg -= doubled*20;
        }
        int king = board.kingSq(color).index(), forward = king/8 + (ci == 0 ? 1 : -1);
        if (forward >= 0 && forward < 8)
            for (int f = std::max(0, king%8-1); f < std::min(8, king%8+2); ++f)
                if (pawns & (1ULL << (forward*8+f))) cmg += 12;
        auto ring = attacks::king(Square(king));
        while (ring) if (board.isAttacked(ring.pop(), ~color)) cmg -= 9;
        int sign = ci == 0 ? 1 : -1; mg += sign*cmg; eg += sign*ceg;
    }
    phase = std::min(24, phase);
    int numerator = mg*phase + eg*(24-phase);
    // Python // округляет вниз, в том числе отрицательные значения.
    int score = numerator >= 0 ? numerator/24 : -((-numerator+23)/24);
    if (board.occ().count() == 3) {
        const auto majors = board.pieces(PieceType::ROOK) | board.pieces(PieceType::QUEEN);
        if (majors) {
            const Color attacker = (majors & board.us(Color::WHITE)) ? Color::WHITE : Color::BLACK;
            const auto friendly = board.kingSq(attacker), enemy = board.kingSq(~attacker);
            const int file = enemy.index() % 8, rank = enemy.index() / 8;
            const int edge = std::min({file, 7-file, rank, 7-rank});
            // Для мата ладьёй или ферзём подводим своего короля и оттесняем чужого к краю.
            const int bonus = 40*(3-edge) + 16*(7-Square::distance(friendly, enemy));
            score += attacker == Color::WHITE ? bonus : -bonus;
        }
    }
    return (board.sideToMove() == Color::WHITE ? score : -score) + 10;
}

Board load_board(const char* fen) {
    Board board;
    if (!fen || !board.setFen(fen) || board.pieces(PieceType::KING, Color::WHITE).count() != 1
            || board.pieces(PieceType::KING, Color::BLACK).count() != 1)
        throw std::invalid_argument("Invalid standard chess FEN");
    return board;
}

Movelist parse_moves(const Board& board, const char* text) {
    Movelist result;
    std::istringstream input(text ? text : "");
    std::string word;
    while (input >> word) {
        auto move = uci::uciToMove(board, word);
        if (!board.isLegal(move)) throw std::invalid_argument("Illegal root move");
        if (std::find(result.begin(), result.end(), move) == result.end()) result.add(move);
    }
    return result;
}

struct Entry {
    uint64_t key = 0;
    int score = 0, depth = -1, bound = EXACT;
    Move move{Move::NO_MOVE};
};
struct Stopped {};

struct Engine {
    std::vector<Entry> tt;
    Board board;
    uint64_t nodes = 0, max_nodes = 0, signature = 0;
    std::array<std::vector<Move>, MAX_PLY+2> pv;
    std::array<std::array<Move, 2>, MAX_PLY+2> killers;
    int history[2][64][64]{};
    Movelist roots;
    Move root_preference{Move::NO_MOVE};
    std::unordered_map<uint16_t, int> book;
    Clock::time_point started;
    double hard = 0, soft = 0;
    StopCallback stop = nullptr;
    InfoCallback info = nullptr;
    bool selective = true;

    explicit Engine(int mb) { resize(mb); }
    void resize(int mb) {
        if (mb < 1 || mb > 1024) throw std::invalid_argument("Hash must be 1..1024 MB");
        size_t size = 1;
        while (size*2 <= size_t(mb)*1024*1024/sizeof(Entry)) size *= 2;
        tt.assign(size, Entry{});
    }
    double elapsed() const { return std::chrono::duration<double>(Clock::now()-started).count(); }
    void check(bool force = false) {
        if ((max_nodes && nodes >= max_nodes)
                || ((force || (nodes & 127) == 0) && hard > 0 && elapsed() >= hard)
                || ((force || (nodes & 1023) == 0) && stop && stop())) throw Stopped{};
    }
    void visit() { check(); ++nodes; }
    uint64_t push(Move m) {
        const auto previous = signature;
        const auto rights = board.castlingRights();
        const bool en_passant = board.enpassantSq() != Square::NO_SQ;
        // В ключ включаем право взятия на проходе только при легальном взятии.
        board.makeMove<true>(m);
        // После необратимого хода старые позиции уже не могут повториться.
        // Сумма хранит кратность позиций без выделения памяти на каждом узле.
        if (board.halfMoveClock() == 0 || en_passant || !(rights == board.castlingRights())) signature = 0;
        signature += mix(board.hash());
        return previous;
    }
    void pop(Move m, uint64_t previous) { board.unmakeMove(m); signature = previous; }
    uint64_t key() const { return board.hash() ^ mix(signature) ^ mix(board.halfMoveClock()); }
    bool draw() const {
        return board.halfMoveClock() >= 100 || insufficient(board) || board.isRepetition(2);
    }
    static int pack(int value, int ply) {
        return value >= MATE_THRESHOLD ? value+ply : value <= -MATE_THRESHOLD ? value-ply : value;
    }
    static int unpack(int value, int ply) {
        return value >= MATE_THRESHOLD ? value-ply : value <= -MATE_THRESHOLD ? value+ply : value;
    }
    int priority(Move m, Move tt_move, int ply) const {
        if (m == tt_move) return 10000000;
        int promotion = m.typeOf() == Move::PROMOTION ? MG[int(m.promotionType())] : 0;
        if (board.isCapture(m)) {
            int victim = m.typeOf() == Move::ENPASSANT ? 0 : int(board.at<PieceType>(m.to()));
            return 1000000 + MG[victim]*16 - MG[int(board.at<PieceType>(m.from()))] + promotion;
        }
        if (promotion) return 900000 + promotion;
        if (m == killers[ply][0]) return 800000;
        if (m == killers[ply][1]) return 799999;
        int value = history[int(board.sideToMove())][m.from().index()][m.to().index()];
        if (ply == 0) {
            auto found = book.find(m.move());
            if (found != book.end()) value += found->second;
        }
        return value;
    }
    void ordered(Movelist& moves, Move tt_move, int ply) {
        if (moves.size() < 2) return;
        struct RankedMove { int64_t rank; Move move; };
        std::array<RankedMove, constants::MAX_MOVES> ranked;
        // Индекс сохраняет исходный порядок при равных оценках без буфера stable_sort.
        for (int i = 0; i < moves.size(); ++i) {
            const auto score = int64_t(priority(moves[i], tt_move, ply));
            ranked[i] = {score * constants::MAX_MOVES - i, moves[i]};
        }
        std::sort(ranked.begin(), ranked.begin() + moves.size(),
                  [](const auto& a, const auto& b) { return a.rank > b.rank; });
        for (int i = 0; i < moves.size(); ++i) moves[i] = ranked[i].move;
    }
    Movelist legal() const {
        Movelist list; movegen::legalmoves(list, board);
        return list;
    }
    void set_pv(int ply, Move m) {
        pv[ply] = {m}; pv[ply].insert(pv[ply].end(), pv[ply+1].begin(), pv[ply+1].end());
    }
    int quiescence(int alpha, int beta, int ply, int qdepth) {
        visit(); pv[ply].clear();
        const bool checked = board.inCheck();
        Movelist moves;
        // При шахе всё равно понадобятся все ответы. Для проверки пата достаточно одного хода.
        if (checked) {
            movegen::legalmoves(moves, board);
            if (moves.empty()) return -MATE+ply;
        } else if (!movegen::anylegalmoves(board)) return 0;
        if (draw()) return 0;
        if (ply >= MAX_PLY-1) return evaluate(board);
        if (!checked) {
            int stand = evaluate(board);
            if (stand >= beta) return stand;
            alpha = std::max(alpha, stand);
            if (qdepth >= 16) return alpha;
            const auto side = board.sideToMove();
            const auto promotion_rank = side == Color::WHITE ? 0x00ff000000000000ULL : 0x000000000000ff00ULL;
            if (board.pieces(PieceType::PAWN, side).getBits() & promotion_rank) {
                // Генератор взятий не включает превращения без взятия.
                const auto candidates = legal();
                for (Move m : candidates)
                    if (board.isCapture(m) || m.typeOf() == Move::PROMOTION) moves.add(m);
            } else {
                movegen::legalmoves<movegen::MoveGenType::CAPTURE>(moves, board);
            }
        }
        ordered(moves, Move(Move::NO_MOVE), ply);
        for (Move m : moves) {
            const auto previous = push(m);
            int score;
            try { score = -quiescence(-beta, -alpha, ply+1, qdepth+1); }
            catch (...) { pop(m, previous); throw; }
            pop(m, previous);
            if (score >= beta) return score;
            if (score > alpha) { alpha = score; set_pv(ply, m); }
        }
        return alpha;
    }
    int negamax(int depth, int alpha, int beta, int ply) {
        if (depth <= 0) return quiescence(alpha, beta, ply, 0);
        visit(); pv[ply].clear();
        auto moves = legal(); bool checked = board.inCheck();
        if (moves.empty()) return checked ? -MATE+ply : 0;
        if (ply > 0 && draw()) return 0;
        if (ply >= MAX_PLY-1) return evaluate(board);
        const bool restricted_root = ply == 0 && roots.size() != moves.size();
        if (ply == 0) moves = roots;
        int original_alpha = alpha;
        uint64_t hash = key(); Entry entry = tt[hash & (tt.size()-1)];
        Move tt_move(Move::NO_MOVE);
        if (entry.key == hash && entry.depth >= 0
                && std::find(moves.begin(), moves.end(), entry.move) != moves.end()) tt_move = entry.move;
        // Корень всегда пересчитываем: список разрешённых корневых ходов меняется.
        if (ply > 0 && entry.key == hash && entry.depth >= depth) {
            int score = unpack(entry.score, ply);
            if (entry.bound == EXACT || (entry.bound == LOWER && score >= beta)
                    || (entry.bound == UPPER && score <= alpha)) {
                if (tt_move.move()) pv[ply] = {tt_move};
                return score;
            }
        }
        ordered(moves, ply == 0 && root_preference.move() ? root_preference : tt_move, ply);
        int best = -INF; Move best_move(Move::NO_MOVE);
        for (int index = 0; index < moves.size(); ++index) {
            Move m = moves[index]; bool quiet = !board.isCapture(m) && m.typeOf() != Move::PROMOTION;
            const auto previous = push(m);
            int score;
            try {
                if (index == 0) score = -negamax(depth-1, -beta, -alpha, ply+1);
                else {
                    // LMR: тихий поздний ход проверяется полностью, если улучшает ответ.
                    int reduction = selective && depth >= 3 && index >= 4 && quiet && !checked
                                    && !board.inCheck() && beta-alpha == 1
                                    && m != killers[ply][0] && m != killers[ply][1];
                    score = -negamax(depth-1-reduction, -alpha-1, -alpha, ply+1);
                    if (reduction && score > alpha) score = -negamax(depth-1, -alpha-1, -alpha, ply+1);
                    if (alpha < score && score < beta) score = -negamax(depth-1, -beta, -alpha, ply+1);
                }
            } catch (...) { pop(m, previous); throw; }
            pop(m, previous);
            if (score > best) { best = score; best_move = m; }
            if (score > alpha) { alpha = score; set_pv(ply, m); }
            if (alpha >= beta) {
                if (quiet) {
                    if (killers[ply][0] != m) { killers[ply][1] = killers[ply][0]; killers[ply][0] = m; }
                    int& h = history[int(board.sideToMove())][m.from().index()][m.to().index()];
                    h = std::min(200000, h+depth*depth);
                }
                break;
            }
        }
        int bound = best <= original_alpha ? UPPER : best >= beta ? LOWER : EXACT;
        Entry& slot = tt[hash & (tt.size()-1)];
        if (!restricted_root && (slot.key != hash || depth >= slot.depth))
            slot = Entry{hash, pack(best, ply), depth, bound, best_move};
        return best;
    }
    std::string record(int score, int depth, bool stopped, const std::vector<Move>& line) const {
        std::ostringstream out;
        out.precision(12); out << score << ' ' << depth << ' ' << nodes << ' ' << elapsed() << ' ' << stopped;
        for (Move m : line) out << ' ' << uci::moveToUci(m);
        return out.str();
    }
    std::string search(const char* fen, const char* moves, const char* restricted, const char* hints,
                       double seconds, double target, int depth_limit, uint64_t node_limit,
                       StopCallback stop_callback, InfoCallback info_callback, bool use_lmr) {
        started = Clock::now(); hard = seconds; soft = target; max_nodes = node_limit; nodes = 0;
        stop = stop_callback; info = info_callback; selective = use_lmr;
        board = load_board(fen); signature = mix(board.hash());
        std::istringstream replay(moves ? moves : ""); std::string word;
        while (replay >> word) {
            Move m = uci::uciToMove(board, word);
            if (!board.isLegal(m)) throw std::invalid_argument("Illegal game history");
            push(m);
        }
        roots = legal();
        if (roots.empty()) return record(board.inCheck() ? -MATE : 0, 0, false, {});
        if (insufficient(board) || board.halfMoveClock() >= 150 || board.isRepetition(4))
            return record(0, 0, false, {});
        if (restricted && *restricted) roots = parse_moves(board, restricted);
        book.clear(); std::istringstream hint_input(hints ? hints : "");
        while (hint_input >> word) {
            auto separator = word.find(':');
            if (separator == std::string::npos) throw std::invalid_argument("Invalid opening hint");
            Move m = uci::uciToMove(board, word.substr(0, separator));
            double weight = std::stod(word.substr(separator+1));
            if (!board.isLegal(m) || !std::isfinite(weight)) throw std::invalid_argument("Invalid opening hint");
            book[m.move()] = int(std::max(-1000000.0, std::min(100000.0, weight*1000)));
        }
        std::memset(history, 0, sizeof(history));
        for (auto& pair : killers) pair = {Move(Move::NO_MOVE), Move(Move::NO_MOVE)};
        for (auto& line : pv) line.clear();
        root_preference = Move(Move::NO_MOVE);
        ordered(roots, root_preference, 0);
        std::vector<Move> best_line{roots.front()}; int best_score = evaluate(board), completed = 0, stable = 0;
        bool stopped = false;
        int ceiling = depth_limit == 0 ? MAX_PLY-1 : depth_limit;
        for (int depth = 1; depth <= ceiling; ++depth) {
            try {
                check(true);
                int alpha = depth >= 4 ? std::max(-INF, best_score-40) : -INF;
                int beta = depth >= 4 ? std::min(INF, best_score+40) : INF;
                int score = negamax(depth, alpha, beta, 0);
                if (score <= alpha || score >= beta) score = negamax(depth, -INF, INF, 0);
                if (pv[0].empty()) throw std::runtime_error("Missing principal variation");
                stable = pv[0][0] == best_line[0] && std::abs(score-best_score) <= 20 ? stable+1 : 0;
                best_score = score; best_line = pv[0]; completed = depth;
                root_preference = best_line.front();
                if (info) { auto text = record(score, depth, false, best_line); info(text.c_str()); }
                if (std::abs(score) >= MATE_THRESHOLD && MATE-std::abs(score) <= depth) break;
                if (soft > 0 && elapsed() >= soft && stable >= 3 && depth >= 4) break;
            } catch (const Stopped&) { stopped = true; break; }
        }
        return record(best_score, completed, stopped, best_line);
    }
};

void output(const std::string& text, char* dest, size_t size) {
    if (!dest || size <= text.size()) throw std::invalid_argument("Output buffer too small");
    std::memcpy(dest, text.c_str(), text.size()+1);
}
uint64_t perft(Board& board, int depth) {
    if (depth == 0) return 1;
    Movelist moves; movegen::legalmoves(moves, board);
    if (depth == 1) return moves.size();
    uint64_t nodes = 0;
    for (auto m : moves) { board.makeMove(m); nodes += perft(board, depth-1); board.unmakeMove(m); }
    return nodes;
}
} // namespace simplecat

// Узкий C ABI: Python передаёт строки и числа, C++ не зависит от Python ABI.
// Исключения никогда не пересекают границу DLL; ошибки возвращаются строкой.
SC_API int sc_abi_version() { return 1; }
SC_API void* sc_create(int mb) { try { return new simplecat::Engine(mb); } catch (...) { return nullptr; } }
SC_API void sc_destroy(void* engine) { delete static_cast<simplecat::Engine*>(engine); }
SC_API int sc_resize(void* engine, int mb) {
    try { static_cast<simplecat::Engine*>(engine)->resize(mb); return 0; } catch (...) { return -1; }
}
SC_API void sc_clear(void* engine) {
    auto e = static_cast<simplecat::Engine*>(engine);
    std::fill(e->tt.begin(), e->tt.end(), simplecat::Entry{});
}
SC_API int sc_search(void* engine, const char* fen, const char* moves, const char* roots, const char* hints,
                     double seconds, double soft, int depth, uint64_t nodes,
                     simplecat::StopCallback stop, simplecat::InfoCallback info, int selective,
                     char* dest, size_t size) {
    try {
        if (!engine || depth < 0 || depth >= simplecat::MAX_PLY || !std::isfinite(seconds)
                || !std::isfinite(soft) || seconds < 0 || soft < 0 || soft > seconds)
            throw std::invalid_argument("Invalid native search limits");
        auto text = static_cast<simplecat::Engine*>(engine)->search(fen, moves, roots, hints,
                          seconds, soft, depth, nodes, stop, info, selective != 0);
        simplecat::output(text, dest, size); return 0;
    } catch (const std::exception& e) {
        if (dest && size) { std::strncpy(dest, e.what(), size-1); dest[size-1] = 0; }
        return -1;
    } catch (...) { return -2; }
}
SC_API int64_t sc_perft(const char* fen, int depth) {
    try {
        if (depth < 0 || depth > 8) return -1;
        auto board = simplecat::load_board(fen); return int64_t(simplecat::perft(board, depth));
    } catch (...) { return -1; }
}
SC_API int sc_evaluate(const char* fen) {
    try { return simplecat::evaluate(simplecat::load_board(fen)); } catch (...) { return 1000000; }
}
SC_API int sc_legal(const char* fen, char* dest, size_t size) {
    try {
        auto board = simplecat::load_board(fen); chess::Movelist moves;
        chess::movegen::legalmoves(moves, board); std::string text;
        for (auto m : moves) { if (!text.empty()) text += ' '; text += chess::uci::moveToUci(m); }
        simplecat::output(text, dest, size); return 0;
    } catch (...) { return -1; }
}
