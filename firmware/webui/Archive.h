// Archive: the long record, kept in flash through restarts and updates. One record every 5 minutes for over 2 years,
// and one every hour for almost 5 years (for long graphs), each with the minimum, average and maximum of every
// reading. The oldest are overwritten. Real readings only: nothing is recorded while the simulation is on.
//
// Storage: the "ffat" partition of the 16M Flash (3MB APP/9.9MB FATFS) scheme, used directly and not as a file
// system: two rings of 4 kB sectors. A record goes to flash as soon as it is complete, in the next blank slot, so
// a power cut loses only the 5 minutes under way; a sector is erased only when the ring comes back to it.
// Firmware updates leave it alone; "Erase All Flash" and flashing webui.ino.merged.bin erase it.
//
// Time: UTC. Until NTP answers, the readings wait in PSRAM (up to 24 h), and take their right time afterwards.
#pragma once
#include "App.h"

#define ARCH_FINE_S   300               // seconds per record in each ring
#define ARCH_HOUR_S   3600
#define ARCH_NONE     (-32768)          // no reading in that interval (any of the int16_t)
#define ARCH_RH_NONE  255
#define ARCH_PER_SECTOR 113             // records in a 4 kB sector, after its header

enum ArchRing : uint8_t { ARCH_FINE, ARCH_HOUR };

// Little-endian, as stored and as served. [0] minimum, [1] average, [2] maximum. The minimum and the maximum are those
// of 10 s averages, so one bad reading doesn't stand out for years; the sound's maximum is its loudest 1/8 s.
struct __attribute__((packed)) ArchRec
{
    uint32_t t;                         // the interval's start, UTC (Unix time), a multiple of its length
    int16_t  co2[3];                    // ppm
    int16_t  tin[3], tout[3];           // 0.1 C
    int16_t  snd[3];                    // 0.1 dB; the average is of the energy (Leq)
    uint8_t  rh[3];                     // 0.5 %
    uint8_t  fan;                       // average, %
    uint8_t  open;                      // share of the time the damper was open, %
    uint8_t  cover;                     // share of the interval with readings, % (less around a restart)
    uint16_t crc;                       // of the bytes before
};

// What GET /api/archive sends before the records.
struct __attribute__((packed)) ArchHeader
{
    uint32_t version;                   // 1
    uint32_t recSize;                   // sizeof(ArchRec)
    uint32_t interval;                  // seconds per record
    uint32_t now;                       // UTC, 0: not known yet
    uint32_t oldest, newest;            // the first and last records kept, UTC (0: none)
    uint32_t limit;                     // records per answer at most: if that many came, ask again after the last one
};

void ArchiveBegin();
// Call every control step with the real readings (not the simulation's), about once a second.
void ArchiveAdd(const Inputs& in, float fanPct, bool open);
// Call from the loop: writes what is complete. utc: 0 if not known yet. canWrite: false holds the writes back (the
// damper moves: erasing a sector stalls both cores for some 50 ms).
void ArchivePoll(uint32_t utc, bool canWrite);

// Reading, from any task. A ring's sectors are numbered in the order they were filled: from *first to *end - 1.
void     ArchiveSectors(ArchRing r, uint32_t* first, uint32_t* end);
// The records of one sector between from and to (UTC, both included) into out (ARCH_PER_SECTOR of them); how many.
int      ArchiveRead(ArchRing r, uint32_t sector, uint32_t from, uint32_t to, ArchRec* out);
void     ArchiveSpan(ArchRing r, uint32_t* oldest, uint32_t* newest);      // UTC; 0: no record
void     ArchivePrint(Print& out, int n);                                  // the console's answer, with the last n
