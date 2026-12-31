#ifndef BURSTFRAMES_H__
#define BURSTFRAMES_H__

#include "../core/Buffer.h"
#include <cstdint>
#include <iostream>
#include <vector>

/*
 * WHAT A BURST'S READER HOLDS EVERY FRAME AGAINST. A writer puts its own index
 * and a number into each payload, and numbers its frames from 0 with no gap. A
 * ring keeps each writer's order, so the reader knows the one number that may
 * come next from each. A count can't tell a frame from an older one that still
 * stood in its slot; this can.
 *
 * read() stands ahead of markConsumed: after that the slot is a writer's again.
 */
struct BurstFrames
{
    explicit BurstFrames(int writers) : next(writers, 0) {}

    void read(const ETCS::LBuffer& frame)
    {
        int writer = -1, number = -1;
        ETCS::LBuffer copy = frame;
        copy >> writer >> number;

        const bool known = writer >= 0 && writer < static_cast<int>(next.size());
        if (known && number == next[writer]) ++next[writer];
        else
        {
            if (wrong++ == 0) { at = frames; from = writer; got = number; due = known ? next[writer] : -1; }
            if (known && number > next[writer]) next[writer] = number + 1;
        }
        ++frames;
    }

    // After the reader has returned. Says where the first wrong frame stood.
    bool asWritten() const
    {
        if (wrong != 0)
            std::cout << "  [INFO] " << wrong << " of " << frames << " frames wrong, the first at " << at
                      << ": writer " << from << ", number " << got << ", due " << due << "\n";
        return wrong == 0;
    }

    std::vector<int> next;          // by writer: the number of its next frame
    uint64_t         frames = 0, wrong = 0, at = 0;
    int              from = 0, got = 0, due = 0;    // of the first wrong frame
};

#endif // BURSTFRAMES_H__
