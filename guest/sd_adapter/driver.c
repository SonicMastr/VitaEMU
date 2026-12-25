// A driver for an SD card on a passive adapter in the PlayStation Vita's memory card slot. It takes the
// place of the functions that SceMsif has for a Memory Stick, and uses that module's lock, memory and
// controller. How a card can be reached at all through that controller: docs/hardware/sd-adapter.md.
//
// It is position independent and has no data of its own: whoever puts it into memory fills in `kernel`.
// guest/sd_adapter/build.py makes src/machine/adapter_driver_code.h of it.
//
// This file is part of VitaEMU, under the GNU General Public License, version 2 only.

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

// What it uses of SceMsif's own data (firmware 3.65).
struct Context {
    volatile u8 *registers;
    u32 memory_block;
    int started;  // cleared when the console wakes up: the card has lost its supply by then
    u32 event_flag;
    u8 mutex[0x68];
    void *work;  // 96 KB, for a DMA that is not used here
    u8 more[0x3B4];
    int tick_enabled;
};

struct Kernel {
    struct Context *msif;
    int (*lock)(void *mutex);
    int (*unlock)(void *mutex);
    int (*delay)(u32 microseconds);
    int (*disable_interrupt)(u32 number);
    int (*set_clock)(u32 select);
    int (*card_is_in)(void);
    int (*power_tick)(u32 kind);
};

// What it keeps between two calls, in the work memory.
struct State {
    volatile u8 *registers;
    u32 rca;      // the card's address
    u32 sectors;
    u32 after;    // clocks from a command to where its answer says "ready"
    u32 window;   // bytes to record for a sector
    u32 at;       // clocks in `line`
    u32 failures;
    u32 line[128];
    u32 packet[514];
};

int start_card(void);
int get_info(u32 *info);
int read_sectors(u32 sector, u8 *data, u32 count);
int write_sectors(u32 sector, const u8 *data, u32 count);
int zero_sectors(u32 sector, u32 count);
int format(u32 mode);
int get_media_id(u32 *id);
int still_there(void);

// First in the image: where its functions are, in the order of docs/hardware/sd-adapter.md, and the kernel's.
__attribute__((section(".head"), used, visibility("hidden"))) struct {
    int (*entry[8])();
    struct Kernel kernel;
} head = {{start_card, get_info, read_sectors, write_sectors, zero_sectors, format, get_media_id, still_there}, {0}};

#define K (head.kernel)
#define REG16(s, o) (*(volatile u16 *)((s)->registers + (o)))
#define REG32(s, o) (*(volatile u32 *)((s)->registers + (o)))

enum { COMMAND = 0x30, FIFO = 0x34, STATUS = 0x38, CONTROL = 0x3C };
enum { TIMEOUT = 0x0100, READY = 0x1000, FIFO_READY = 0x4000, OVER = TIMEOUT | READY, DATA0 = 0x80 };
enum { READ_CLEARS = 0x4000, RESET = 0x8000, ONE_LINE = 0x80, HOST = 0x20 };
enum { WRITE_PACKET = 0xD000, READ_PACKET = 0x2000 };
enum { SECTOR = 512, FULL_WINDOW = 2040, ANSWER = 64 + 48 + 8, LONG_ANSWER = 64 + 136 + 8, PATIENT = 7 };
enum { INTERRUPT = 61, MHZ_12 = 0, MHZ_24 = 1 };

#define ERROR(n) ((int)(0x803D0000u | (n)))
enum { BAD_ARGUMENT = 0x01, UNALIGNED = 0x02, NOT_MOUNTED = 0x07, CANCELLED = 0x09, NOT_READY = 0x20, NO_CARD = 0x21,
       READ_FAILED = 0x23, WRITE_FAILED = 0x24 };

static struct State *state(void) { return K.msif->work; }

// Between two looks at a register; eight bytes take 2.7 us at 24 MHz.
static void pause(void) {
    for (u32 n = 60; n; n--)
        __asm__ volatile("");
}

// Packets.

static void lines(struct State *s, u32 one, u32 patience) { REG16(s, CONTROL) = READ_CLEARS | HOST | (one ? ONE_LINE : 0) | patience; }

// Waits until eight bytes can go through the FIFO, or until the packet is over. Reading clears what has happened.
static u32 wait_for(struct State *s, u32 what) {
    u32 seen = 0;
    for (u32 n = 200000; n; n--) {
        seen |= REG16(s, STATUS);
        if (seen & what)
            break;
        pause();
    }
    return seen;
}

static u32 send(struct State *s, const u32 *data, u32 size) {
    u32 seen = 0;
    REG16(s, COMMAND) = WRITE_PACKET | size;
    for (u32 n = (size + 7) / 8; n; n--) {
        seen = wait_for(s, FIFO_READY | OVER);
        if (!(seen & FIFO_READY))
            return seen;
        REG32(s, FIFO) = *data++;
        REG32(s, FIFO) = *data++;
    }
    return wait_for(s, OVER);
}

static int receive(struct State *s, u32 *data, u32 size) {
    REG16(s, COMMAND) = READ_PACKET | size;
    for (u32 n = size / 8; n; n--) {
        if (!(wait_for(s, FIFO_READY | TIMEOUT) & FIFO_READY))
            return 0;
        *data++ = REG32(s, FIFO);
        *data++ = REG32(s, FIFO);
    }
    wait_for(s, OVER);  // with a wrong checksum: an SD card knows nothing of a Memory Stick's
    return 1;
}

// Commands. They go in packets on four lines, one clock for half a byte, whose bit 1 is DATA1: the card's CMD.

static void put(struct State *s, u32 level) {
    u8 *const byte = (u8 *)s->line + s->at / 2;
    const u32 half = level ? 0xF : 0xD;
    *byte = s->at++ & 1 ? *byte | half : half << 4;
}

static void ones(struct State *s, u32 clocks) {
    while (clocks--)
        put(s, 1);
}

// So many clocks first that nothing on the line before can have been the start of a command.
static void line(struct State *s, u32 clocks) {
    s->at = 0;
    ones(s, clocks);
}

static void command(struct State *s, u32 index, u32 argument, u32 clocks) {
    u32 sum = 0;
    for (int n = 39; n >= 0; n--) {
        const u32 bit = n > 31 ? (0x40 | index) >> (n - 32) & 1 : argument >> n & 1;
        put(s, bit);
        sum = sum << 1 ^ ((sum >> 6 ^ bit) & 1 ? 0x09 : 0);
    }
    sum = sum << 1 | 1;
    for (int n = 7; n >= 0; n--)
        put(s, sum >> n & 1);
    ones(s, clocks);
}

static u32 tell(struct State *s, u32 patience) {
    lines(s, 0, patience);
    return send(s, s->line, s->at / 2) & READY;
}

static void rest(struct State *s) {  // of an answer that nobody needs
    line(s, 128);
    tell(s, 1);
}

static void stop(struct State *s) {
    line(s, 56);
    command(s, 12, 0, ANSWER);
    tell(s, 1);
}

// Command 17 right after one that no card knows: its answer then ends in 0 and 1 in turn, which is "ready".
static void ask_sector(struct State *s, u32 sector, u32 clocks) {
    command(s, 5, 0, 8);
    command(s, 17, sector, clocks);
}

static int sector_exists(struct State *s, u32 sector) {
    line(s, 56);
    ask_sector(s, sector, s->after);
    const u32 is = tell(s, PATIENT);
    stop(s);
    return is != 0;
}

// Is it in idle state still? Only there it knows command 8, and gives back the pattern: "ready" again, but
// eight clocks earlier in the answer than command 17's.
static int is_idle(struct State *s) {
    line(s, 56);
    command(s, 8, 0x1AA, s->after - 8);
    const u32 is = tell(s, PATIENT);
    rest(s);
    return is != 0;
}

static int select(struct State *s, u32 rca) {
    line(s, 56);
    command(s, 7, rca << 16, ANSWER);
    ask_sector(s, 0, s->after);
    if (!tell(s, PATIENT))
        return 0;
    stop(s);
    // Once more: it can have been the sector of a card that got its address some guesses ago, and was not heard.
    if (!sector_exists(s, 0))
        return 0;
    s->rca = rca;
    return 1;
}

static int guess_address(struct State *s) {
    if (s->rca && select(s, s->rca))  // often it is the one of the last time
        return 1;
    for (u32 n = 1; n < 0x10000; n++)
        if (select(s, n))
            return 1;
    return 0;
}

static int find_card(struct State *s) {
    // How fast it answers is not known: three places to look for "ready" cover what the standard allows.
    static const u8 places[3] = {28, 50, 72};
    u32 n;

    K.set_clock(MHZ_12);
    REG16(s, CONTROL) = RESET;
    for (n = 1000; n && REG16(s, CONTROL) & RESET; n--)
        pause();
    K.delay(1000);
    rest(s);
    line(s, 56);
    command(s, 0, 0, 8);
    tell(s, 1);
    for (n = 0; n < 3; n++) {
        s->after = places[n];
        if (is_idle(s))
            break;
    }
    if (n == 3)
        return ERROR(NO_CARD);
    for (n = 0;; n++) {
        line(s, 56);
        command(s, 55, 0, ANSWER);
        command(s, 41, 0x40FF8000, ANSWER);
        tell(s, 1);
        if (!is_idle(s))
            break;
        if (n == 150)
            return ERROR(NOT_READY);
        K.delay(10000);
    }
    line(s, 56);
    command(s, 2, 0, LONG_ANSWER);
    command(s, 3, 0, ANSWER);
    tell(s, 1);

    // Its address cannot be read, only guessed. A card may take another time for command 17 than for 8.
    K.set_clock(MHZ_24);
    if (!guess_address(s)) {
        for (n = 0; n < 3; n++) {
            s->after = places[n];
            if (guess_address(s))
                break;
        }
        if (n == 3)
            return ERROR(NOT_READY);
    }
    u32 is = 0, is_not = 0x80000000;
    while (is_not - is > 1) {
        const u32 middle = is + (is_not - is) / 2;
        if (sector_exists(s, middle))
            is = middle;
        else
            is_not = middle;
    }
    s->sectors = is + 1;
    s->window = FULL_WINDOW;
    return 0;
}

// Sectors. They go in packets on one line, over DATA0.

static u32 checksum(u32 sum, u32 word) {  // of four bytes, the highest first
    for (int n = 24; n >= 0; n -= 8) {
        sum = (sum >> 8 | sum << 8) & 0xFFFF;
        sum ^= word >> n & 0xFF;
        sum ^= (sum & 0xFF) >> 4;
        sum = (sum ^ sum << 12) & 0xFFFF;
        sum ^= (sum & 0xFF) << 5;
    }
    return sum;
}

static int read_sector(struct State *s, u32 sector, u32 *data) {
    // The end of this packet and the beginning of the next one take 19 clocks on their own.
    line(s, 57);
    ask_sector(s, sector, s->after - 19);
    tell(s, 1);
    lines(s, 1, PATIENT);
    const u32 size = s->window;
    if (!receive(s, s->packet, size))
        return 0;
    const u8 *const bytes = (const u8 *)s->packet;
    u32 n = 1;  // the first bits can be of the answer's end
    while (n < size && bytes[n] == 0xFF)
        n++;
    if (n == size)
        return 0;
    const u32 from = 8 * n + __builtin_clz((u32)(u8)~bytes[n] << 24) + 1, end = from + 8 * SECTOR + 16;
    if (end > 8 * size)
        return 0;
    const u32 *from_word = s->packet + from / 32;
    const u32 shift = from % 32;
    u32 now = __builtin_bswap32(*from_word++), sum = 0;
#define NEXT(word) \
    do { \
        const u32 next = __builtin_bswap32(*from_word++); \
        word = shift ? now << shift | next >> (32 - shift) : now; \
        now = next; \
    } while (0)
    for (n = SECTOR / 4; n; n--) {
        u32 word;
        NEXT(word);
        sum = checksum(sum, word);
        *data++ = __builtin_bswap32(word);
    }
    u32 last;
    NEXT(last);
    if (last >> 16 != sum)
        return 0;
    // The next one will take about as long to come: with 512 clocks more.
    const u32 window = (end + 512 + 63) / 64 * 8;
    s->window = window < FULL_WINDOW ? window : FULL_WINDOW;
    return 1;
}

// Between packets DATA0 is the card's: low while it is busy.
static int is_busy(struct State *s) {
    lines(s, 0, 1);
    return !(REG16(s, STATUS) & DATA0);
}

static int wait_while_busy(struct State *s) {
    static const u32 clocks[2] = {0xFFFFFFFF, 0xFFFFFFFF};
    for (u32 n = 0; n < 5000; n++) {
        if (!is_busy(s))
            return 1;
        if (n > 40)
            K.delay(100);
        lines(s, 1, 1);
        send(s, clocks, 1);
    }
    return 0;
}

// One sector with a command of its own. Several with one command do not work: a packet begins with clocks in
// which DATA0 is low, and a card that waits for the next block takes them for its start.
static int write_sector(struct State *s, u32 sector, const u32 *data) {
    line(s, 56);
    command(s, 24, sector, 0);
    tell(s, 1);
    u32 *to = s->packet, sum = 0;
    *to++ = 0xFFFFFFFF;  // the answer to the command goes on in these clocks
    *to++ = 0xFFFFFFFF;
    *to++ = 0xFFFFFFFF;
    *to++ = 0xFEFFFFFF;  // the last bit is the block's start
    for (u32 n = SECTOR / 4; n; n--) {
        const u32 word = data ? *data++ : 0;
        *to++ = word;
        sum = checksum(sum, __builtin_bswap32(word));
    }
    *to = __builtin_bswap32(sum << 16 | 0xFFFF);
    lines(s, 1, 1);
    send(s, s->packet, 16 + SECTOR + 3);
    return is_busy(s) && wait_while_busy(s);  // a card that is not busy now did not take it
}

// What the rest of the firmware calls.

static int enter(struct State **s) {
    const int result = K.lock(K.msif->mutex);
    if (result < 0)
        return result;
    K.disable_interrupt(INTERRUPT);  // the driver looks for itself, and the module's handler knows no SD card
    *s = state();
    (*s)->registers = K.msif->registers;
    return 0;
}

static int leave(int result) {
    if (K.msif->tick_enabled)
        K.power_tick(16);
    K.unlock(K.msif->mutex);
    return result;
}

static int begin(struct State *s) {
    K.msif->started = 0;
    const int result = find_card(s);
    K.msif->started = !result;
    return result;
}

static int is_wrong(struct State *s, u32 sector, u32 count) { return sector >= s->sectors || count > s->sectors - sector; }

static int transfer(u32 sector, const void *data, u32 count, int write) {
    struct State *s;
    if (!count)
        return ERROR(BAD_ARGUMENT);
    if ((u32)data & 3)
        return ERROR(UNALIGNED);
    int result = enter(&s);
    if (result < 0)
        return result;
    if (!K.msif->started)
        result = begin(s);
    if (!result && is_wrong(s, sector, count))
        result = ERROR(BAD_ARGUMENT);
    u32 *to = (u32 *)data;
    for (; !result && count; count--, sector++) {
        int tries = 5;
        while (--tries && !(write ? write_sector(s, sector, to) : read_sector(s, sector, to))) {
            s->failures++;
            stop(s);
            s->window = FULL_WINDOW;
        }
        if (!tries)
            result = ERROR(write ? WRITE_FAILED : READ_FAILED);
        if (to)
            to += SECTOR / 4;
    }
    return leave(result);
}

int start_card(void) {
    struct State *s;
    const int result = enter(&s);
    return result < 0 ? result : leave(begin(s));
}

int read_sectors(u32 sector, u8 *data, u32 count) { return data ? transfer(sector, data, count, 0) : ERROR(BAD_ARGUMENT); }

int write_sectors(u32 sector, const u8 *data, u32 count) { return data ? transfer(sector, data, count, 1) : ERROR(BAD_ARGUMENT); }

int zero_sectors(u32 sector, u32 count) { return transfer(sector, 0, count, 1); }

int get_info(u32 *info) {
    struct State *s;
    if (!info)
        return ERROR(BAD_ARGUMENT);
    const int result = enter(&s);
    if (result < 0)
        return result;
    if (!K.msif->started)
        return leave(ERROR(NOT_MOUNTED));
    for (u32 n = 0; n < 16; n++)
        info[n] = 0;
    info[0] = 2;  // the kind that the firmware mounts: a Memory Stick PRO
    info[2] = info[4] = s->sectors << 9;
    info[3] = info[5] = s->sectors >> 23;
    info[6] = SECTOR;
    info[8] = 0x8000;  // of one cluster
    return leave(0);
}

int format(u32 mode) {
    struct State *s;
    if (mode > 1)
        return ERROR(BAD_ARGUMENT);
    const int result = enter(&s);
    return result < 0 ? result : leave(K.msif->started ? 0 : ERROR(NOT_MOUNTED));  // nothing below the sectors to do
}

int get_media_id(u32 *id) {
    struct State *s;
    const int result = enter(&s);
    if (result < 0)
        return result;
    if (!K.msif->started)
        return leave(ERROR(NOT_MOUNTED));
    if (id) {  // the card has a number of its own, but no way to tell it here
        id[0] = 0x61204453;  // "SD adapter"
        id[1] = 0x74706164;
        id[2] = 0x00007265;
        id[3] = s->sectors;
    }
    return leave(0);
}

int still_there(void) {
    K.delay(25000);
    if (!K.card_is_in())
        return ERROR(CANCELLED);
    struct State *const s = state();
    // Not on the stack: it is small.
    return read_sectors(0, (u8 *)(s + 1), 1) ? ERROR(CANCELLED) : 0;
}
