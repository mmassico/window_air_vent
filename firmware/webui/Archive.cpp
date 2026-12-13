#include "Archive.h"
#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <time.h>
#include "Log.h"

#define SECTOR        4096
#define HOUR_SECTORS  384               // 1.5 MB: 4.9 years of hourly records; the 5-minute ones get the rest
#define MAGIC         0x31435241        // "ARC1"
#define T_NONE        0xFFFFFFFFu       // a blank slot (erased flash), or a sector without records
#define BLOCK_S       10                // the readings are averaged over this first
#define BLOCKS_MAX    (24 * 3600 / BLOCK_S)     // waiting for the time, or for the damper to stop
#define BLOCKS_RAM    60                // ... without PSRAM
#define GAP_S         5                 // no readings for this long (the simulation was on): drop the partial block
#define CLOCK_BACK_S  3600              // the clock went back by less: skip the time already recorded

static_assert(sizeof(ArchRec) == 36, "the record's layout is fixed: it is in flash");

struct SecHead
{
    uint32_t magic;
    uint16_t recSize, interval;         // of the ring: a sector from another layout is not taken for one of ours
    uint32_t seq;                       // counts the sectors opened in this ring, from 1
    uint32_t crc;                       // of the bytes before
};
static_assert(sizeof(SecHead) + ARCH_PER_SECTOR * sizeof(ArchRec) <= SECTOR, "a sector's records don't fit");

struct Ring
{
    uint32_t  interval;
    uint32_t  base, count;              // its sectors in the partition
    uint32_t  head, seq;                // the sector being filled, and its number (0: nothing written yet)
    uint32_t  slot;                     // its next blank slot
    uint32_t  lastT;                    // the last record (0: none)
    uint32_t *tMin, *tMax;              // each sector's first and last record (T_NONE: no record)
};

enum { CO2, TIN, TOUT, SND, RH, READINGS };

// Readings averaged over BLOCK_S. NAN: none.
struct Block
{
    uint32_t up;                        // its end, seconds since boot
    float    v[READINGS];
    float    sndMax;
    float    fan, open;                 // %
};

// Minimum, average and maximum under way, from blocks or from shorter records.
struct Agg
{
    uint32_t t;                         // the interval's start
    float    weight;                    // of everything added (0: empty)
    float    mn[READINGS], mx[READINGS], sum[READINGS], w[READINGS];
    float    fan, open;
};

static const esp_partition_t* s_part;
static SemaphoreHandle_t      s_lock;   // the rings: written by the loop, read by the web server's task
static Ring                   s_ring[2];
static Agg                    s_agg[2]; // the record under way in each ring (loop only)

static Block*   s_block;                // complete, not recorded yet (loop only)
static uint32_t s_blockCap, s_blockFirst, s_blockCount;

static uint32_t upSeconds()
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

static uint16_t recCrc(const ArchRec& r)
{
    return esp_rom_crc16_le(0, (const uint8_t*)&r, offsetof(ArchRec, crc));
}

static bool recOk(const ArchRec& r)
{
    return r.t != T_NONE && r.crc == recCrc(r);
}

static bool blank(const ArchRec& r)
{
    const uint8_t* b = (const uint8_t*)&r;
    for (size_t i = 0; i < sizeof(r); i++)
        if (b[i] != 0xFF)
            return false;
    return true;
}

// ------------------------------------------------------------------------------------------------
// The rings in flash
// ------------------------------------------------------------------------------------------------

static uint32_t sectorAt(const Ring& r, uint32_t i)
{
    return (r.base + i) * SECTOR;
}

static uint32_t slotAt(uint32_t slot)
{
    return sizeof(SecHead) + slot * sizeof(ArchRec);
}

// Finds the sector being filled and its next blank slot, and each sector's time span. buf: a sector's records.
static void ringScan(Ring& r, ArchRec* buf)
{
    for (uint32_t i = 0; i < r.count; i++)
    {
        SecHead h;
        r.tMin[i] = r.tMax[i] = T_NONE;
        if (esp_partition_read(s_part, sectorAt(r, i), &h, sizeof(h)) != ESP_OK || h.magic != MAGIC
            || h.recSize != sizeof(ArchRec) || h.interval != r.interval
            || h.crc != esp_rom_crc32_le(0, (const uint8_t*)&h, offsetof(SecHead, crc)))
            continue;

        // A full sector: its first and last slots are enough. Else (the one being filled, a cut write): all of it.
        ArchRec a, b;
        uint32_t used = 0;
        if (esp_partition_read(s_part, sectorAt(r, i) + slotAt(0), &a, sizeof(a)) == ESP_OK && recOk(a)
            && esp_partition_read(s_part, sectorAt(r, i) + slotAt(ARCH_PER_SECTOR - 1), &b, sizeof(b)) == ESP_OK && recOk(b))
        {
            r.tMin[i] = a.t;
            r.tMax[i] = b.t;
            used = ARCH_PER_SECTOR;
        }
        else if (esp_partition_read(s_part, sectorAt(r, i) + slotAt(0), buf, ARCH_PER_SECTOR * sizeof(ArchRec)) == ESP_OK)
            for (uint32_t k = 0; k < ARCH_PER_SECTOR; k++)
            {
                if (!blank(buf[k]))
                    used = k + 1;
                if (!recOk(buf[k]))
                    continue;
                if (r.tMin[i] == T_NONE)
                    r.tMin[i] = buf[k].t;
                r.tMax[i] = buf[k].t;
            }
        else
            used = ARCH_PER_SECTOR;             // unreadable: write nothing more in it
        if (h.seq > r.seq)
        {
            r.seq = h.seq;
            r.head = i;
            r.slot = used;
        }
    }
    for (uint32_t back = 0; r.seq && back < r.count && back < r.seq && !r.lastT; back++)
    {
        uint32_t i = (r.head + r.count - back) % r.count;
        if (r.tMax[i] != T_NONE)
            r.lastT = r.tMax[i];
    }
}

// Opens the next sector, erasing what it held: the oldest records, or whatever was there before the first lap.
static bool ringOpen(Ring& r)
{
    uint32_t i = r.seq ? (r.head + 1) % r.count : 0;
    SecHead  h = { MAGIC, sizeof(ArchRec), (uint16_t)r.interval, r.seq + 1, 0 };
    h.crc = esp_rom_crc32_le(0, (const uint8_t*)&h, offsetof(SecHead, crc));
    r.tMin[i] = r.tMax[i] = T_NONE;
    if (esp_partition_erase_range(s_part, sectorAt(r, i), SECTOR) != ESP_OK
        || esp_partition_write(s_part, sectorAt(r, i), &h, sizeof(h)) != ESP_OK)
        return false;
    r.head = i;
    r.seq++;
    r.slot = 0;
    return true;
}

// Adds a record after the last one.
static void ringPut(Ring& r, const ArchRec& rec)
{
    static bool failed;
    bool        back = r.lastT && rec.t <= r.lastT;
    if (back && r.lastT - rec.t < CLOCK_BACK_S)
        return;                                 // already recorded
    if (back)
        Log("Archive: the clock went back by %lu s", (unsigned long)(r.lastT - rec.t));

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = true;
    if (!r.seq || r.slot >= ARCH_PER_SECTOR || back)    // back: a new sector, so that time only goes up inside one
        ok = ringOpen(r);
    if (ok)
    {
        ok = esp_partition_write(s_part, sectorAt(r, r.head) + slotAt(r.slot), &rec, sizeof(rec)) == ESP_OK;
        r.slot++;                               // even if it failed: that slot may not be blank any more
    }
    if (ok)
    {
        if (r.tMin[r.head] == T_NONE)
            r.tMin[r.head] = rec.t;
        r.tMax[r.head] = r.lastT = rec.t;
    }
    xSemaphoreGive(s_lock);

    if (ok == failed)                           // say it once, not every 5 minutes
        Log(ok ? "Archive: writing to flash works again" : "Archive: writing to flash FAILED");
    failed = !ok;
}

// ------------------------------------------------------------------------------------------------
// Minimum, average, maximum
// ------------------------------------------------------------------------------------------------

static const float SCALE[READINGS] = { 1, 10, 10, 10, 2 };      // record units per unit

static void aggAdd(Agg& a, int i, float mn, float avg, float mx, float weight)
{
    if (isnan(avg))
        return;
    if (a.w[i] == 0 || mn < a.mn[i]) a.mn[i] = mn;
    if (a.w[i] == 0 || mx > a.mx[i]) a.mx[i] = mx;
    a.sum[i] += (i == SND ? powf(10, avg / 10) : avg) * weight;
    a.w[i]   += weight;
}

static void aggRest(Agg& a, float fan, float open, float weight)
{
    a.fan    += fan * weight;
    a.open   += open * weight;
    a.weight += weight;
}

static int16_t pack(int i, float v)
{
    return (int16_t)lroundf(constrain(v * SCALE[i], -32000.0f, 32000.0f));
}

static void fields(ArchRec& r, int16_t* f[READINGS - 1])
{
    uint8_t* b = (uint8_t*)&r;                  // through offsets: the struct is packed
    f[CO2]  = (int16_t*)(b + offsetof(ArchRec, co2));
    f[TIN]  = (int16_t*)(b + offsetof(ArchRec, tin));
    f[TOUT] = (int16_t*)(b + offsetof(ArchRec, tout));
    f[SND]  = (int16_t*)(b + offsetof(ArchRec, snd));
}

// The record of a complete interval; full: the weight of an interval without a gap.
static ArchRec aggRecord(const Agg& a, float full)
{
    ArchRec  r = {};
    int16_t* f[READINGS - 1];
    fields(r, f);
    r.t = a.t;
    for (int i = 0; i < READINGS; i++)
    {
        bool  ok = a.w[i] > 0;
        float avg = ok ? a.sum[i] / a.w[i] : 0;
        if (i == SND && ok)
            avg = 10 * log10f(avg);
        float v[3] = { a.mn[i], avg, a.mx[i] };
        for (int k = 0; k < 3; k++)
            if (i == RH)
                r.rh[k] = ok ? (uint8_t)constrain(pack(i, v[k]), 0, 200) : ARCH_RH_NONE;
            else
                f[i][k] = ok ? pack(i, v[k]) : ARCH_NONE;
    }
    r.fan   = (uint8_t)lroundf(constrain(a.fan / a.weight, 0.0f, 100.0f));
    r.open  = (uint8_t)lroundf(constrain(a.open / a.weight, 0.0f, 100.0f));
    r.cover = (uint8_t)lroundf(constrain(a.weight * 100 / full, 1.0f, 100.0f));
    r.crc   = recCrc(r);
    return r;
}

static void hourFlush()
{
    Agg& a = s_agg[ARCH_HOUR];
    if (a.weight > 0)
        ringPut(s_ring[ARCH_HOUR], aggRecord(a, 100.0f * ARCH_HOUR_S / ARCH_FINE_S));
    a = {};
}

// Adds a 5-minute record to its hour. The hour is written with its last one, or when a later hour starts.
static void hourAdd(const ArchRec& rec)
{
    Agg&     a = s_agg[ARCH_HOUR];
    uint32_t t = rec.t - rec.t % ARCH_HOUR_S;
    if (a.weight > 0 && t != a.t)
        hourFlush();
    a.t = t;
    ArchRec  r = rec;
    int16_t* f[READINGS - 1];
    fields(r, f);
    for (int i = 0; i < READINGS; i++)
    {
        float v[3];
        bool  ok = i == RH ? r.rh[1] != ARCH_RH_NONE : f[i][1] != ARCH_NONE;
        for (int k = 0; k < 3; k++)
            v[k] = (i == RH ? r.rh[k] : f[i][k]) / SCALE[i];
        if (ok)
            aggAdd(a, i, v[0], v[1], v[2], r.cover);
    }
    aggRest(a, r.fan, r.open, r.cover);
    if (rec.t % ARCH_HOUR_S == ARCH_HOUR_S - ARCH_FINE_S)
        hourFlush();
}

static void fineFlush()
{
    Agg& a = s_agg[ARCH_FINE];
    if (a.weight > 0)
    {
        ArchRec r = aggRecord(a, (float)ARCH_FINE_S / BLOCK_S);
        uint32_t before = s_ring[ARCH_FINE].lastT;
        ringPut(s_ring[ARCH_FINE], r);
        if (s_ring[ARCH_FINE].lastT != before)  // recorded: the hour gets exactly what the ring has
            hourAdd(r);
    }
    a = {};
}

// Adds a block to its 5 minutes; utc: the block's middle.
static void fineAdd(const Block& b, uint32_t utc)
{
    Agg&     a = s_agg[ARCH_FINE];
    uint32_t t = utc - utc % ARCH_FINE_S;
    if (a.weight > 0 && t < a.t && a.t - t < CLOCK_BACK_S)
        t = a.t;                                // NTP set the clock back a little: stay in the interval under way
    if (a.weight > 0 && t != a.t)
        fineFlush();
    a.t = t;
    for (int i = 0; i < READINGS; i++)
        aggAdd(a, i, b.v[i], b.v[i], i == SND && !isnan(b.sndMax) ? b.sndMax : b.v[i], 1);
    aggRest(a, b.fan, b.open, 1);
}

// ------------------------------------------------------------------------------------------------
// From the control step to the flash
// ------------------------------------------------------------------------------------------------

static void* psAlloc(size_t n)
{
    void* p = ps_malloc(n);
    return p ? p : malloc(n);
}

void ArchiveBegin()
{
    s_lock = xSemaphoreCreateMutex();
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "ffat");
    uint32_t sectors = s_part ? s_part->size / SECTOR : 0;
    if (sectors < 2 * HOUR_SECTORS)
    {
        s_part = nullptr;
        Log("Archive off: no large \"ffat\" partition (see the partition scheme in firmware/README.md)");
        return;
    }

    ArchRec* buf = (ArchRec*)malloc(ARCH_PER_SECTOR * sizeof(ArchRec));
    uint32_t* span = (uint32_t*)psAlloc(2 * sectors * sizeof(uint32_t));
    s_blockCap = BLOCKS_MAX;
    s_block = (Block*)ps_malloc(s_blockCap * sizeof(Block));
    if (!s_block)
    {
        s_blockCap = BLOCKS_RAM;
        s_block = (Block*)malloc(s_blockCap * sizeof(Block));
    }
    if (!buf || !span || !s_block)
    {
        free(buf);
        free(span);
        free(s_block);
        s_part = nullptr;
        Log("Archive off: no memory");
        return;
    }

    uint32_t t0 = millis();
    s_ring[ARCH_HOUR] = { ARCH_HOUR_S, 0, HOUR_SECTORS, 0, 0, 0, 0, span, span + sectors };
    s_ring[ARCH_FINE] = { ARCH_FINE_S, HOUR_SECTORS, sectors - HOUR_SECTORS, 0, 0, 0, 0,
                          span + HOUR_SECTORS, span + sectors + HOUR_SECTORS };
    ringScan(s_ring[ARCH_FINE], buf);
    ringScan(s_ring[ARCH_HOUR], buf);

    // The hour under way at the restart, and any the hourly ring missed, from the 5-minute records.
    uint32_t from = s_ring[ARCH_HOUR].lastT ? s_ring[ARCH_HOUR].lastT + ARCH_HOUR_S : 0;
    uint32_t first, end;
    ArchiveSectors(ARCH_FINE, &first, &end);
    for (uint32_t s = first; s < end; s++)
    {
        int n = ArchiveRead(ARCH_FINE, s, from, T_NONE - 1, buf);
        for (int i = 0; i < n; i++)
            hourAdd(buf[i]);
    }
    free(buf);

    uint32_t oldest, newest;
    ArchiveSpan(ARCH_FINE, &oldest, &newest);
    if (newest)
    {
        char   tm[24];
        time_t t = newest;
        struct tm g;
        gmtime_r(&t, &g);
        strftime(tm, sizeof(tm), "%Y-%m-%d %H:%M", &g);
        Log("Archive: %lu days, last record %s UTC (read in %lu ms)", (unsigned long)((newest - oldest) / 86400), tm,
            (unsigned long)(millis() - t0));
    }
    else
        Log("Archive: empty (read in %lu ms)", (unsigned long)(millis() - t0));
}

void ArchiveAdd(const Inputs& in, float fanPct, bool open)
{
    static struct { float sum[READINGS]; int n[READINGS]; float sndMax, fan; int open, steps; uint32_t start; } acc;
    static uint32_t last;
    if (!s_part)
        return;
    uint32_t now = upSeconds();
    if (acc.steps && now - last > GAP_S)
        acc.steps = 0;
    last = now;
    if (!acc.steps)
    {
        acc = {};
        acc.sndMax = NAN;
        acc.start = now;
    }

    const bool  ok[READINGS] = { in.co2Ok, in.tinOk, in.toutOk, in.sndOk, in.rhOk };
    const float v[READINGS]  = { in.co2, in.tin, in.tout, in.snd, in.rh };
    for (int i = 0; i < READINGS; i++)
        if (ok[i])
        {
            acc.sum[i] += i == SND ? powf(10, v[i] / 10) : v[i];
            acc.n[i]++;
        }
    if (in.sndOk && in.sndMax > SND_NONE && !(acc.sndMax >= in.sndMax))
        acc.sndMax = in.sndMax;
    acc.fan  += fanPct;
    acc.open += open;
    acc.steps++;
    if (now - acc.start < BLOCK_S - 1 || acc.steps < 2)     // steps at 0, 1, ... 9 s
        return;

    Block b;
    b.up = now;
    for (int i = 0; i < READINGS; i++)
        b.v[i] = acc.n[i] ? acc.sum[i] / acc.n[i] : NAN;
    if (acc.n[SND])
        b.v[SND] = 10 * log10f(b.v[SND]);
    b.sndMax = acc.sndMax;
    b.fan    = acc.fan / acc.steps;
    b.open   = acc.open * 100.0f / acc.steps;
    acc.steps = 0;

    if (s_blockCount == s_blockCap)             // full: the oldest goes
    {
        s_blockFirst = (s_blockFirst + 1) % s_blockCap;
        s_blockCount--;
    }
    s_block[(s_blockFirst + s_blockCount++) % s_blockCap] = b;
}

void ArchivePoll(uint32_t utc, bool canWrite)
{
    if (!s_part || !utc || !canWrite || !s_blockCount)
        return;
    uint32_t up = upSeconds();
    for (; s_blockCount; s_blockCount--)
    {
        const Block& b = s_block[s_blockFirst];
        fineAdd(b, utc - (up - b.up) - BLOCK_S / 2);
        s_blockFirst = (s_blockFirst + 1) % s_blockCap;
    }
}

// ------------------------------------------------------------------------------------------------
// Reading
// ------------------------------------------------------------------------------------------------

void ArchiveSectors(ArchRing ring, uint32_t* first, uint32_t* end)
{
    const Ring& r = s_ring[ring];
    *first = *end = 0;
    if (!s_part)
        return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (r.seq)
    {
        *end   = r.seq + 1;
        *first = r.seq > r.count ? r.seq + 1 - r.count : 1;
    }
    xSemaphoreGive(s_lock);
}

int ArchiveRead(ArchRing ring, uint32_t sector, uint32_t from, uint32_t to, ArchRec* out)
{
    const Ring& r = s_ring[ring];
    int         n = 0;
    if (!s_part)
        return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (sector && sector <= r.seq && r.seq - sector < r.count)      // not overwritten since
    {
        uint32_t i = (r.head + r.count - (r.seq - sector)) % r.count;
        if (r.tMin[i] != T_NONE && r.tMin[i] <= to && r.tMax[i] >= from
            && esp_partition_read(s_part, sectorAt(r, i) + slotAt(0), out, ARCH_PER_SECTOR * sizeof(ArchRec)) == ESP_OK)
            for (int k = 0; k < ARCH_PER_SECTOR; k++)
                if (recOk(out[k]) && out[k].t >= from && out[k].t <= to)
                    out[n++] = out[k];
    }
    xSemaphoreGive(s_lock);
    return n;
}

void ArchiveSpan(ArchRing ring, uint32_t* oldest, uint32_t* newest)
{
    const Ring& r = s_ring[ring];
    *oldest = *newest = 0;
    if (!s_part)
        return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *newest = r.lastT;
    for (uint32_t back = min(r.seq, r.count); back > 0 && !*oldest; back--)
    {
        uint32_t i = (r.head + r.count - (back - 1)) % r.count;
        if (r.tMin[i] != T_NONE)
            *oldest = r.tMin[i];
    }
    xSemaphoreGive(s_lock);
}

static void printTime(Print& out, uint32_t utc)
{
    char   tm[24];
    time_t t = utc;
    struct tm l;
    localtime_r(&t, &l);
    strftime(tm, sizeof(tm), "%Y-%m-%d %H:%M", &l);
    out.print(tm);
}

void ArchivePrint(Print& out, int n)
{
    if (!s_part)
    {
        out.print("Archive off: the log says why\n");
        return;
    }
    for (int k = 0; k < 2; k++)
    {
        uint32_t first, end, oldest, newest;
        ArchiveSectors((ArchRing)k, &first, &end);
        ArchiveSpan((ArchRing)k, &oldest, &newest);
        out.printf("%s: ", k == ARCH_FINE ? "Every 5 min" : "Every hour");
        if (newest)
        {
            printTime(out, oldest);
            out.print(" to ");
            printTime(out, newest);
            out.printf(", %lu of %lu sectors used\n", (unsigned long)(end - first), (unsigned long)s_ring[k].count);
        }
        else
            out.print("no record yet\n");
    }
    out.printf("Waiting: %lu readings of 10 s%s\n", (unsigned long)s_blockCount,
               s_blockCount > 6 ? " (no time from NTP yet?)" : "");

    uint32_t first, end;
    ArchiveSectors(ARCH_FINE, &first, &end);
    ArchRec* buf = (ArchRec*)malloc(ARCH_PER_SECTOR * sizeof(ArchRec));
    if (!buf || n <= 0 || first == end)
    {
        free(buf);
        return;
    }
    out.print("Minimum/average/maximum (local time; CO2 ppm, C, dB, %):\n");
    uint32_t from = end - first > 1 ? end - 2 : end - 1;    // the last two sectors have enough
    int      skip = -n;
    for (uint32_t s = from; s < end; s++)
        skip += ArchiveRead(ARCH_FINE, s, 0, T_NONE - 1, buf);
    for (uint32_t s = from; s < end; s++)
    {
        int got = ArchiveRead(ARCH_FINE, s, 0, T_NONE - 1, buf);
        for (int i = 0; i < got; i++)
        {
            if (skip-- > 0)
                continue;
            const ArchRec& r = buf[i];
            auto three = [&](const char* name, const int16_t v[3], float k, int dec) {
                if (v[1] == ARCH_NONE) out.printf("  %s --", name);
                else out.printf("  %s %.*f/%.*f/%.*f", name, dec, v[0] / k, dec, v[1] / k, dec, v[2] / k);
            };
            int16_t v[3];
            printTime(out, r.t);
            memcpy(v, r.co2, sizeof(v));  three("CO2", v, 1, 0);
            memcpy(v, r.tin, sizeof(v));  three("in", v, 10, 1);
            memcpy(v, r.tout, sizeof(v)); three("out", v, 10, 1);
            memcpy(v, r.snd, sizeof(v));  three("sound", v, 10, 1);
            for (int k = 0; k < 3; k++)
                v[k] = r.rh[1] == ARCH_RH_NONE ? ARCH_NONE : r.rh[k];
            three("RH", v, 2, 1);
            out.printf("  fans %d  open %d  cover %d\n", r.fan, r.open, r.cover);
        }
    }
    free(buf);
}
