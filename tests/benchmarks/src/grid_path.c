/* Four-way breadth-first search. The fixture has an impassable border. */
#include "grid_payload.h"

#define WIDTH 64
#define CELLS (WIDTH * 48)
#define DIST ((volatile unsigned *)0x8000)

static unsigned queue[CELLS];
static unsigned tail;

static void visit(unsigned cell, unsigned distance) {
    if (!walls[cell] && DIST[cell] == 0xffffu) {
        DIST[cell] = distance;
        queue[tail++] = cell;
    }
}

int k_none(void) { return 0; }

int k_grid_path(void) {
    unsigned i, head = 0;
    for (i = 0; i < CELLS; ++i)
        DIST[i] = 0xffffu;
    tail = 0;
    visit(WIDTH + 1, 0);
    while (head != tail) {
        unsigned cell = queue[head++];
        unsigned next = DIST[cell] + 1;
        visit(cell - 1, next);
        visit(cell + 1, next);
        visit(cell - WIDTH, next);
        visit(cell + WIDTH, next);
    }
    return 0;
}

int main(void) { return KERNEL(); }
