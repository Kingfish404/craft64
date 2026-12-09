#include <defs.h>
#include "wall.h"
#include <string.h>

// The recursive entry and its result are exported by Vice's perft.c.
extern void Perft(int depth, S_BOARD *pos);
extern long leafNodes;

// Fixed depth and no GUI. The UCI transcript uses virtual time.
int GetTimeMs(void) { return 0; }
void ReadInput(S_SEARCHINFO *info) { (void)info; }

int main(int argc, char **argv) {
    if (argc != 2 || (strcmp(argv[1], "short") && strcmp(argv[1], "long"))) return 2;
    bool longer = !strcmp(argv[1], "long");
    int depth = longer ? 4 : 3;
    S_BOARD board = {0};
    S_SEARCHINFO info = {.depth = longer ? 6 : 4, .GAME_MODE = UCIMODE};
    srand(1);
    AllInit();
    EngineOptions->UseBook = FALSE;
    InitHashTable(board.HashTable, 4);
    if (ParseFen("r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1", &board))
        return 1;
    uint64_t start = wall_ns();
    Perft(depth, &board);
    uint64_t perft_ns = wall_ns() - start;
    if (leafNodes != (longer ? 4085603 : 97862)) return 1;
    printf("perft depth=%d leaves=%ld\n", depth, leafNodes);

    if (ParseFen("r1b1k2r/ppppnppp/2n2q2/2b5/3NP3/2P1B3/PP3PPP/RN1QKB1R w KQkq - 0 1", &board))
        return 1;
    start = wall_ns();
    SearchPosition(&board, &info);
    uint64_t search_ns = wall_ns() - start;
    if (info.stopped || !board.PvArray[0] || info.nodes <= 0) return 1;
    printf("timing perft_nps=%.3f search_nps=%.3f\n", per_second((uint64_t)leafNodes, perft_ns),
           per_second((uint64_t)info.nodes, search_ns));
    free(board.HashTable->pTable);
    return 0;
}
