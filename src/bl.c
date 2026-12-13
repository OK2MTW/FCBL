// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Copyright (c) 2026 OK2MTW
// FCBL - bootloader for STM32G031G8 boards (Matek CRSF-PWM-6), shared by the
// CRSF-PWM Stabilizer and the FC IO module. Spec: SPEC.md of the FCBL project.
//
// Flash layout (2 kB pages):
//   0x08000000-0x080027FF  bootloader (max 10 kB)
//   0x08002800-0x08002FFF  request page (byte 0 = 1 -> cable update,
//                          2 -> radio update; layout compatible with Matek)
//   0x08003000-0x0800FFFF  application (0x0800F800 = application settings)
//
// The bootloader listens on both UARTs at the same time (115200 8N1):
//   USART1 PB6/PB7 (Tx1/Rx1, receiver side) - primary
//   USART2 PA2/PA3 (Tx2/Rx2, GPS / PC)
// It stays in the bootloader when: there is no valid application, the
// application asked for it (byte 0 of the request page = 1), or a valid
// frame arrived during the window after reset. Otherwise it jumps to the
// application after BOOT_WINDOW_MS.
//
// Protocol v1 (cable, tools/iobl.py):
//   host -> BL: A5 cmd lenL lenH payload crcL crcH
//   BL -> host: 5A status lenL lenH payload crcL crcH
//   CRC16-CCITT (poly 0x1021, init 0xFFFF) over cmd/status, len, payload.
//
// v2 - "radio mode" (byte 0 of the request page = 2, set by the application
// on a command from Lua): USART1 runs CRSF at 420 kbaud (ELRS receiver) and
// the firmware arrives in pieces inside CRSF 0x32 frames (Command, ID 0xA5)
// from a transmitter Lua script (msfw.lua, fcfw.lua) or another host (ESP). The same CRSF frames are also
// accepted on USART2 (115200, test from a PC); protocol v1 keeps working on
// USART2. The first double word of the application (SP + reset vector) is
// written only after the CRC of the whole image checks out -> an interrupted
// transfer never starts an incomplete firmware. Flag 2 stays until a
// successful END.
//   Lua -> BL: dest C8, orig EA, A5, sub, data..., crcBA (poly 0xBA)
//     0x10 PING                  -> 0x90 state(1=BL), version, max(4), next(4)
//     0x11 START size(4) crc(4)  -> erase pages -> 0x91 st, next(4)
//     0x12 DATA offset(4) data (multiple of 8, max 48) -> 0x92 st, next(4)
//     0x13 END                   -> CRC32 check -> 0x93 st -> application
//   Numbers big endian (as CRSF). Reply: dest EA, orig C8, A5, sub|0x80.
//   No valid frame for 60 s and a valid application -> back to the application.

#include <stdint.h>

#define BL_VERSION      2u
#define BOOT_WINDOW_MS  300u
#define FRAME_TIMEOUT   100u      // ms between bytes inside a frame
#define MAX_PAYLOAD     264u      // 4 B address + 256 B data + reserve

#define FLASH_BASE      0x08000000u
#define FLASH_END       0x08010000u
#define PAGE_SIZE       2048u
#define SETTINGS_ADDR   0x08002800u
#define APP_ADDR        0x08003000u
#define APP_FIRST_PAGE  ((APP_ADDR - FLASH_BASE) / PAGE_SIZE)
#define PAGE_COUNT      ((FLASH_END - FLASH_BASE) / PAGE_SIZE)
#define RAM_START       0x20000000u
#define RAM_END         0x20002000u

#define REG(a)   (*(volatile uint32_t *)(a))

// RCC
#define RCC_BASE        0x40021000u
#define RCC_IOPRSTR     (RCC_BASE + 0x24)
#define RCC_APBRSTR1    (RCC_BASE + 0x2C)
#define RCC_APBRSTR2    (RCC_BASE + 0x30)
#define RCC_IOPENR      (RCC_BASE + 0x34)
#define RCC_APBENR1     (RCC_BASE + 0x3C)
#define RCC_APBENR2     (RCC_BASE + 0x40)

// GPIO
#define GPIOA_BASE      0x50000000u
#define GPIOB_BASE      0x50000400u
#define GPIOC_BASE      0x50000800u
#define G_MODER         0x00
#define G_PUPDR         0x0C
#define G_BSRR          0x18
#define G_AFRL          0x20

// USART
#define USART1_BASE     0x40013800u
#define USART2_BASE     0x40004400u
#define U_CR1           0x00
#define U_BRR           0x0C
#define U_ISR           0x1C
#define U_ICR           0x20
#define U_RDR           0x24
#define U_TDR           0x28
#define U_ISR_ORE       (1u << 3)
#define U_ISR_RXNE      (1u << 5)
#define U_ISR_TC        (1u << 6)
#define U_ISR_TXE       (1u << 7)
#define UART_BRR_115200 139u      // 16 MHz / 115200 = 138.9
#define UART_BRR_CRSF   38u       // 16 MHz / 420000 = 38.1 (+0.3 %)

// FLASH
#define FLASH_R         0x40022000u
#define F_KEYR          (FLASH_R + 0x08)
#define F_SR            (FLASH_R + 0x10)
#define F_CR            (FLASH_R + 0x14)
#define F_SR_BSY        ((1u << 16) | (1u << 18))   // BSY1 | CFGBSY
#define F_SR_ERR        0xC3FAu
#define F_SR_CLR        0xC3FBu                     // errors + EOP
#define F_CR_PG         (1u << 0)
#define F_CR_PER        (1u << 1)
#define F_CR_STRT       (1u << 16)
#define F_CR_LOCK       (1u << 31)

// SysTick, SCB, DBGMCU
#define SYST_CSR        0xE000E010u
#define SYST_RVR        0xE000E014u
#define SYST_CVR        0xE000E018u
#define SCB_VTOR        0xE000ED08u
#define DBGMCU_IDCODE   0x40015800u

// Commands and states
#define CMD_HELLO   0x01
#define CMD_ERASE   0x02
#define CMD_WRITE   0x03
#define CMD_CRC32   0x04
#define CMD_READ    0x05
#define CMD_GO      0x06

#define ST_OK       0x00
#define ST_BADCMD   0x02
#define ST_BADADDR  0x03
#define ST_FLASH    0x04
#define ST_BADLEN   0x05
#define ST_NOAPP    0x06

// Helpers so the compiler does not call the C library
void *memset(void *d, int c, unsigned n) { uint8_t *p = d; while (n--) *p++ = (uint8_t)c; return d; }
void *memcpy(void *d, const void *s, unsigned n) { uint8_t *p = d; const uint8_t *q = s; while (n--) *p++ = *q++; return d; }

static volatile uint32_t ms;

static void tick_poll(void) {
    if (REG(SYST_CSR) & (1u << 16)) ms++;   // COUNTFLAG every 1 ms
}

// ---------- UART ----------
static void uart_init(uint32_t b, uint32_t brr) {
    REG(b + U_CR1) = 0;
    REG(b + U_BRR) = brr;
    REG(b + U_CR1) = (1u << 0) | (1u << 2) | (1u << 3);  // UE, RE, TE
}

static int uart_get(uint32_t b) {
    uint32_t isr = REG(b + U_ISR);
    if (isr & 0x0Fu) REG(b + U_ICR) = 0x0Fu;            // PE, FE, NE, ORE
    if (isr & U_ISR_RXNE) return (int)(REG(b + U_RDR) & 0xFFu);
    return -1;
}

static void uart_put(uint32_t b, uint8_t c) {
    while (!(REG(b + U_ISR) & U_ISR_TXE)) {}
    REG(b + U_TDR) = c;
}

static void uart_flush(uint32_t b) {
    while (!(REG(b + U_ISR) & U_ISR_TC)) {}
}

// ---------- CRC ----------
static uint16_t crc16_upd(uint16_t crc, uint8_t d) {
    crc ^= (uint16_t)d << 8;
    for (int i = 0; i < 8; i++) crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
    return crc;
}

static uint32_t crc32_calc(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}

// ---------- FLASH ----------
static int f_wait(void) {
    while (REG(F_SR) & F_SR_BSY) {}
    uint32_t sr = REG(F_SR);
    REG(F_SR) = sr & F_SR_CLR;
    return (sr & F_SR_ERR) ? -1 : 0;
}

static void f_unlock(void) {
    if (REG(F_CR) & F_CR_LOCK) {
        REG(F_KEYR) = 0x45670123u;
        REG(F_KEYR) = 0xCDEF89ABu;
    }
}

static void f_lock(void) { REG(F_CR) |= F_CR_LOCK; }

static int f_erase_page(uint32_t page) {
    f_wait();
    REG(F_SR) = F_SR_CLR;
    uint32_t cr = REG(F_CR) & ~((0x3Fu << 3) | 0x7u);
    REG(F_CR) = cr | F_CR_PER | (page << 3);
    REG(F_CR) |= F_CR_STRT;
    int r = f_wait();
    REG(F_CR) &= ~F_CR_PER;
    return r;
}

static int f_prog8(uint32_t addr, const uint8_t *d) {
    uint32_t w0 = d[0] | (d[1] << 8) | (d[2] << 16) | ((uint32_t)d[3] << 24);
    uint32_t w1 = d[4] | (d[5] << 8) | (d[6] << 16) | ((uint32_t)d[7] << 24);
    f_wait();
    REG(F_SR) = F_SR_CLR;
    REG(F_CR) |= F_CR_PG;
    REG(addr) = w0;
    __asm volatile("isb");
    REG(addr + 4) = w1;
    int r = f_wait();
    REG(F_CR) &= ~F_CR_PG;
    return r;
}

// Clear the update request (byte 0 of the request page = 1 or 2),
// keep the rest of the page (first 64 B, Matek uses 56 B).
static void clear_update_flag(void) {
    uint8_t f = *(volatile uint8_t *)SETTINGS_ADDR;
    if (f != 1u && f != 2u) return;
    uint8_t buf[64];
    memcpy(buf, (const void *)SETTINGS_ADDR, sizeof buf);
    buf[0] = 0;
    f_unlock();
    if (f_erase_page((SETTINGS_ADDR - FLASH_BASE) / PAGE_SIZE) == 0) {
        for (uint32_t i = 0; i < sizeof buf; i += 8) f_prog8(SETTINGS_ADDR + i, &buf[i]);
    }
    f_lock();
}

// ---------- Application ----------
static int app_valid(void) {
    uint32_t sp = REG(APP_ADDR);
    uint32_t pc = REG(APP_ADDR + 4);
    return sp > RAM_START && sp <= RAM_END &&
           pc > APP_ADDR && pc < FLASH_END && (pc & 1u);
}

static void led_toggle(void) {
    static uint32_t on;
    on ^= 1u;
    REG(GPIOC_BASE + G_BSRR) = on ? (1u << 14) : (1u << 30);
}

__attribute__((noreturn)) static void jump_app(void) {
    uart_flush(USART1_BASE);
    uart_flush(USART2_BASE);
    REG(SYST_CSR) = 0;
    // peripherals back to their reset state
    REG(RCC_APBRSTR2) = (1u << 14);  REG(RCC_APBRSTR2) = 0;   // USART1
    REG(RCC_APBRSTR1) = (1u << 17);  REG(RCC_APBRSTR1) = 0;   // USART2
    REG(RCC_IOPRSTR) = 0x2Fu;        REG(RCC_IOPRSTR) = 0;    // GPIOA-D,F
    REG(RCC_APBENR1) = 0;
    REG(RCC_APBENR2) = 0;
    REG(RCC_IOPENR) = 0;
    uint32_t sp = REG(APP_ADDR);
    uint32_t pc = REG(APP_ADDR + 4);
    REG(SCB_VTOR) = APP_ADDR;
    __asm volatile("msr msp, %0\n\tbx %1" : : "r"(sp), "r"(pc));
    for (;;) {}
}

// ---------- Frames ----------
typedef struct {
    uint32_t base;
    uint8_t  state, cmd;
    uint16_t len, idx, crc, rxcrc;
    uint32_t last_ms;
    uint8_t  buf[MAX_PAYLOAD];
} port_t;

static port_t ports[2];
static uint8_t tx[MAX_PAYLOAD];
static int stay;

static void send(uint32_t b, uint8_t status, const uint8_t *p, uint16_t n) {
    uint16_t crc = 0xFFFF;
    uint8_t h[3] = { status, (uint8_t)n, (uint8_t)(n >> 8) };
    uart_put(b, 0x5A);
    for (int i = 0; i < 3; i++) { uart_put(b, h[i]); crc = crc16_upd(crc, h[i]); }
    for (uint16_t i = 0; i < n; i++) { uart_put(b, p[i]); crc = crc16_upd(crc, p[i]); }
    uart_put(b, (uint8_t)crc);
    uart_put(b, (uint8_t)(crc >> 8));
}

static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void handle(port_t *pt) {
    uint32_t b = pt->base;
    const uint8_t *p = pt->buf;
    uint16_t n = pt->len;

    switch (pt->cmd) {
    case CMD_HELLO: {
        // "FCBL", version, application start, flash end, page size,
        // chip ID, byte 0 of the request page, valid application
        tx[0] = 'F'; tx[1] = 'C'; tx[2] = 'B'; tx[3] = 'L';
        tx[4] = (uint8_t)BL_VERSION; tx[5] = 0;
        wr32(&tx[6], APP_ADDR);
        wr32(&tx[10], FLASH_END);
        tx[14] = (uint8_t)PAGE_SIZE; tx[15] = (uint8_t)(PAGE_SIZE >> 8);
        wr32(&tx[16], REG(DBGMCU_IDCODE));
        tx[20] = *(volatile uint8_t *)SETTINGS_ADDR;
        tx[21] = (uint8_t)app_valid();
        send(b, ST_OK, tx, 22);
        break;
    }
    case CMD_ERASE: {   // address (4), page count (2)
        if (n != 6) { send(b, ST_BADLEN, 0, 0); break; }
        uint32_t a = rd32(p);
        uint32_t cnt = p[4] | (p[5] << 8);
        uint32_t first = (a - FLASH_BASE) / PAGE_SIZE;
        if (a < APP_ADDR || (a % PAGE_SIZE) || cnt == 0 || first + cnt > PAGE_COUNT) {
            send(b, ST_BADADDR, 0, 0); break;
        }
        f_unlock();
        int err = 0;
        for (uint32_t i = 0; i < cnt && !err; i++) { err = f_erase_page(first + i); tick_poll(); }
        f_lock();
        send(b, err ? ST_FLASH : ST_OK, 0, 0);
        break;
    }
    case CMD_WRITE: {   // address (4), data (multiple of 8, max 256)
        if (n < 12 || ((n - 4) % 8) || n - 4 > 256) { send(b, ST_BADLEN, 0, 0); break; }
        uint32_t a = rd32(p);
        uint32_t dl = n - 4u;
        if (a < APP_ADDR || (a % 8) || a + dl > FLASH_END) { send(b, ST_BADADDR, 0, 0); break; }
        f_unlock();
        int err = 0;
        for (uint32_t i = 0; i < dl && !err; i += 8) err = f_prog8(a + i, p + 4 + i);
        f_lock();
        send(b, err ? ST_FLASH : ST_OK, 0, 0);
        break;
    }
    case CMD_CRC32: {   // address (4), length (4)
        if (n != 8) { send(b, ST_BADLEN, 0, 0); break; }
        uint32_t a = rd32(p), l = rd32(p + 4);
        if (a < FLASH_BASE || l > FLASH_END - FLASH_BASE || a + l > FLASH_END) { send(b, ST_BADADDR, 0, 0); break; }
        wr32(tx, crc32_calc((const uint8_t *)a, l));
        send(b, ST_OK, tx, 4);
        break;
    }
    case CMD_READ: {    // address (4), length (2, max 256)
        if (n != 6) { send(b, ST_BADLEN, 0, 0); break; }
        uint32_t a = rd32(p);
        uint32_t l = p[4] | (p[5] << 8);
        if (l > 256 || a < FLASH_BASE || a + l > FLASH_END) { send(b, ST_BADADDR, 0, 0); break; }
        send(b, ST_OK, (const uint8_t *)a, (uint16_t)l);
        break;
    }
    case CMD_GO:
        if (!app_valid()) { send(b, ST_NOAPP, 0, 0); break; }
        send(b, ST_OK, 0, 0);
        clear_update_flag();
        jump_app();
    default:
        send(b, ST_BADCMD, 0, 0);
        break;
    }
}

// ---------- Radio mode (CRSF) ----------
#define RADIO_APP_END   0x0800F800u     // the application settings page is not erased
#define RADIO_TIMEOUT   60000u
#define R_ST_OK         0
#define R_ST_STATE      1
#define R_ST_SIZE       2
#define R_ST_FLASH      3
#define R_ST_CRC        4
#define R_ST_OFFSET     5

typedef struct {
    uint32_t base;
    uint8_t  state, len, idx;
    uint8_t  buf[64];
} cport_t;

static cport_t cports[2];
static int radio;                       // 1 = radio mode
static uint32_t radio_ms;               // time of the last valid command
static uint32_t r_size, r_crc, r_next;  // size (aligned to 8), CRC32, next expected offset
static uint8_t  r_started;
static uint8_t  r_first[8];             // application SP + reset vector, written at the very end

static uint8_t crc8(uint8_t poly, uint8_t crc, const uint8_t *d, unsigned n) {
    while (n--) {
        crc ^= *d++;
        for (int i = 0; i < 8; i++) crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ poly) : (uint8_t)(crc << 1);
    }
    return crc;
}
static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void pbe32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

// reply to Lua: C8 len 32 | EA C8 A5 sub data... crcBA | crcD5
static void r_reply(uint32_t b, uint8_t sub, const uint8_t *d, uint8_t n) {
    uint8_t f[64];
    f[0] = 0xC8; f[1] = (uint8_t)(n + 7u); f[2] = 0x32;
    f[3] = 0xEA; f[4] = 0xC8; f[5] = 0xA5; f[6] = sub;
    for (uint8_t i = 0; i < n; i++) f[7 + i] = d[i];
    f[7 + n] = crc8(0xBA, 0, &f[2], n + 5u);
    f[8 + n] = crc8(0xD5, 0, &f[2], n + 6u);
    for (uint8_t i = 0; i < n + 9u; i++) uart_put(b, f[i]);
}
static void r_status(uint32_t b, uint8_t sub, uint8_t st) {
    uint8_t d[5]; d[0] = st; pbe32(&d[1], r_next);
    r_reply(b, sub, d, 5);
}

// image CRC32: first 8 B from RAM, the rest from flash
static uint32_t r_image_crc(void) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < r_size; i++) {
        crc ^= i < 8 ? r_first[i] : *(const volatile uint8_t *)(APP_ADDR + i);
        for (int k = 0; k < 8; k++) crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
        if ((i & 1023u) == 0) tick_poll();
    }
    return ~crc;
}

static void r_handle(uint32_t b, uint8_t sub, const uint8_t *d, uint8_t n) {
    radio_ms = ms;
    switch (sub) {
    case 0x10: {                                    // PING
        uint8_t t[11];
        t[0] = 1; t[1] = (uint8_t)BL_VERSION;
        pbe32(&t[2], RADIO_APP_END - APP_ADDR);
        pbe32(&t[6], r_next);
        t[10] = r_started;
        r_reply(b, 0x90, t, sizeof t);
        break;
    }
    case 0x11: {                                    // START size, crc
        if (n != 8) { r_status(b, 0x91, R_ST_SIZE); break; }
        uint32_t sz = be32(d);
        if (sz < 64 || (sz & 7u) || APP_ADDR + sz > RADIO_APP_END) { r_status(b, 0x91, R_ST_SIZE); break; }
        r_started = 0; r_next = 0;
        r_size = sz; r_crc = be32(d + 4);
        uint32_t first = (APP_ADDR - FLASH_BASE) / PAGE_SIZE;
        uint32_t cnt = (sz + PAGE_SIZE - 1u) / PAGE_SIZE;
        f_unlock();
        int err = 0;
        for (uint32_t i = 0; i < cnt && !err; i++) { err = f_erase_page(first + i); tick_poll(); }
        f_lock();
        for (int i = 0; i < 8; i++) r_first[i] = 0xFF;
        if (!err) r_started = 1;
        r_status(b, 0x91, err ? R_ST_FLASH : R_ST_OK);
        break;
    }
    case 0x12: {                                    // DATA offset, data
        if (!r_started) { r_status(b, 0x92, R_ST_STATE); break; }
        if (n < 12 || ((n - 4u) & 7u)) { r_status(b, 0x92, R_ST_SIZE); break; }
        uint32_t off = be32(d), dl = n - 4u;
        if (off != r_next) { r_status(b, 0x92, R_ST_OFFSET); break; }   // Lua rewinds to r_next
        if (off + dl > r_size) { r_status(b, 0x92, R_ST_SIZE); break; }
        const uint8_t *p = d + 4;
        f_unlock();
        int err = 0;
        for (uint32_t i = 0; i < dl && !err; i += 8) {
            if (off + i == 0) { for (int k = 0; k < 8; k++) r_first[k] = p[k]; continue; }
            err = f_prog8(APP_ADDR + off + i, p + i);
        }
        f_lock();
        if (!err) r_next = off + dl;
        r_status(b, 0x92, err ? R_ST_FLASH : R_ST_OK);
        break;
    }
    case 0x13: {                                    // END
        if (!r_started || r_next != r_size) { r_status(b, 0x93, R_ST_STATE); break; }
        if (r_image_crc() != r_crc) { r_status(b, 0x93, R_ST_CRC); break; }
        f_unlock();
        int err = f_prog8(APP_ADDR, r_first);
        f_lock();
        if (err || !app_valid()) { r_status(b, 0x93, R_ST_FLASH); break; }
        r_status(b, 0x93, R_ST_OK);
        // send the reply, then clear the flag and start the application
        for (uint32_t t0 = ms; ms - t0 < 30u;) tick_poll();
        clear_update_flag();
        jump_app();
    }
    default:
        break;
    }
}

static void cport_poll(cport_t *c, int d) {
    switch (c->state) {
    case 0:
        if (d == 0xC8 || d == 0xEE || d == 0xEA || d == 0xEC) c->state = 1;
        break;
    case 1:
        if (d < 2 || d > 62) { c->state = 0; break; }
        c->len = (uint8_t)d; c->idx = 0; c->state = 2;
        break;
    case 2:
        c->buf[c->idx++] = (uint8_t)d;
        if (c->idx >= c->len) {
            c->state = 0;
            const uint8_t *f = c->buf;                     // type, payload..., crcD5
            uint8_t n = (uint8_t)(c->len - 2u);            // payload including crcBA
            if (crc8(0xD5, 0, f, c->len - 1u) != f[c->len - 1u]) break;
            // 0x32: dest, orig, A5, sub, data..., crcBA
            if (f[0] != 0x32 || n < 5 || (f[1] != 0xC8 && f[1] != 0x00) || f[3] != 0xA5) break;
            if (crc8(0xBA, 0, f, n) != f[n]) break;
            r_handle(c->base, f[4], &f[5], (uint8_t)(n - 5u));
        }
        break;
    }
}

static void port_poll(port_t *pt) {
    if (pt->state && (ms - pt->last_ms) > FRAME_TIMEOUT) pt->state = 0;
    int c = uart_get(pt->base);
    if (c < 0) return;
    if (radio) {
        cport_poll(&cports[pt == &ports[0] ? 0 : 1], c);
        if (pt == &ports[0]) return;                // USART1 = CRSF only
    }
    pt->last_ms = ms;
    uint8_t d = (uint8_t)c;
    switch (pt->state) {
    case 0: if (d == 0xA5) { pt->state = 1; pt->crc = 0xFFFF; } break;
    case 1: pt->cmd = d; pt->crc = crc16_upd(pt->crc, d); pt->state = 2; break;
    case 2: pt->len = d; pt->crc = crc16_upd(pt->crc, d); pt->state = 3; break;
    case 3:
        pt->len |= (uint16_t)d << 8; pt->crc = crc16_upd(pt->crc, d); pt->idx = 0;
        if (pt->len > MAX_PAYLOAD) pt->state = 0;
        else pt->state = pt->len ? 4 : 5;
        break;
    case 4:
        pt->buf[pt->idx++] = d; pt->crc = crc16_upd(pt->crc, d);
        if (pt->idx >= pt->len) pt->state = 5;
        break;
    case 5: pt->rxcrc = d; pt->state = 6; break;
    case 6:
        pt->rxcrc |= (uint16_t)d << 8;
        pt->state = 0;
        if (pt->rxcrc == pt->crc) { stay = 1; handle(pt); }
        break;
    }
}

int main(void) {
    // clock: HSI16 after reset -> SYSCLK 16 MHz, PCLK 16 MHz
    REG(RCC_IOPENR) |= (1u << 0) | (1u << 1) | (1u << 2);   // GPIOA, B, C
    REG(RCC_APBENR2) |= (1u << 14);                         // USART1
    REG(RCC_APBENR1) |= (1u << 17);                         // USART2

    // PA2/PA3 AF1 = USART2, pull-up on RX (PA3)
    REG(GPIOA_BASE + G_AFRL) = (REG(GPIOA_BASE + G_AFRL) & ~(0xFFu << 8)) | (1u << 8) | (1u << 12);
    REG(GPIOA_BASE + G_PUPDR) = (REG(GPIOA_BASE + G_PUPDR) & ~(3u << 6)) | (1u << 6);
    REG(GPIOA_BASE + G_MODER) = (REG(GPIOA_BASE + G_MODER) & ~(0xFu << 4)) | (0xAu << 4);
    // PB6/PB7 AF0 = USART1, pull-up on RX (PB7)
    REG(GPIOB_BASE + G_AFRL) &= ~(0xFFu << 24);
    REG(GPIOB_BASE + G_PUPDR) = (REG(GPIOB_BASE + G_PUPDR) & ~(3u << 14)) | (1u << 14);
    REG(GPIOB_BASE + G_MODER) = (REG(GPIOB_BASE + G_MODER) & ~(0xFu << 12)) | (0xAu << 12);
    // PC14 output (LED per the Matek pin map)
    REG(GPIOC_BASE + G_MODER) = (REG(GPIOC_BASE + G_MODER) & ~(3u << 28)) | (1u << 28);

    radio = *(volatile uint8_t *)SETTINGS_ADDR == 2u;
    uart_init(USART1_BASE, radio ? UART_BRR_CRSF : UART_BRR_115200);
    uart_init(USART2_BASE, UART_BRR_115200);
    ports[0].base = cports[0].base = USART1_BASE;
    ports[1].base = cports[1].base = USART2_BASE;

    REG(SYST_RVR) = 16000u - 1u;   // 1 ms
    REG(SYST_CVR) = 0;
    REG(SYST_CSR) = (1u << 2) | (1u << 0);   // CPU clock, enabled, no interrupt

    stay = !app_valid() || *(volatile uint8_t *)SETTINGS_ADDR == 1u || radio;

    uint32_t led_ms = 0;
    for (;;) {
        tick_poll();
        port_poll(&ports[0]);
        port_poll(&ports[1]);
        if (!stay && ms >= BOOT_WINDOW_MS) jump_app();
        // radio mode without a command for 60 s and the application is complete -> back to it
        if (radio && !r_started && ms - radio_ms > RADIO_TIMEOUT && app_valid()) { clear_update_flag(); jump_app(); }
        if (ms - led_ms >= (radio ? 250u : stay ? 100u : 50u)) { led_ms = ms; led_toggle(); }
    }
}

// ---------- Start ----------
extern uint32_t _sidata, _sdata, _edata, _sbss, _ebss, _estack;

void Reset_Handler(void) {
    uint32_t *s = &_sidata, *d = &_sdata;
    while (d < &_edata) *d++ = *s++;
    for (d = &_sbss; d < &_ebss;) *d++ = 0;
    main();
    for (;;) {}
}

void Default_Handler(void) { for (;;) {} }

// fixed location 0x08000040 (right after the vectors): "FCBL", version - read by the application
__attribute__((section(".bl_info"), used))
static const uint8_t bl_info[8] = { 'F', 'C', 'B', 'L', (uint8_t)BL_VERSION, 0, 0, 0 };

__attribute__((section(".isr_vector"), used))
static const void *const vectors[16] = {
    &_estack,
    Reset_Handler,
    Default_Handler,   // NMI
    Default_Handler,   // HardFault
    0, 0, 0, 0, 0, 0, 0,
    Default_Handler,   // SVC
    0, 0,
    Default_Handler,   // PendSV
    Default_Handler,   // SysTick
};
