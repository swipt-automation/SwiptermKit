#include "control/serial.h"

#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>

enum : uint8_t {
    VENDOR_OUT = 0x40,
    VENDOR_IN = 0xC0,
    VENDOR_INTERFACE_OUT = 0x41,
    VENDOR_INTERFACE_IN = 0xC1,
    CLASS_INTERFACE_OUT = 0x21,
};

static bool hardware_flow(const serial_port *port) {
    return port->attributes.c_cflag & (CCTS_OFLOW | CRTS_IFLOW);
}

static uint8_t data_bits(const serial_port *port) {
    switch (port->attributes.c_cflag & CSIZE) {
    case CS5:
        return 5;
    case CS6:
        return 6;
    case CS7:
        return 7;
    default:
        return 8;
    }
}

typedef enum : uint8_t { PARITY_NONE, PARITY_ODD, PARITY_EVEN } parity;

static parity parity_of(const serial_port *port) {
    tcflag_t flags = port->attributes.c_cflag;
    return !(flags & PARENB) ? PARITY_NONE : flags & PARODD ? PARITY_ODD : PARITY_EVEN;
}

static uint16_t line_bits(const serial_port *port) {
    return (uint16_t)((port->lines & TIOCM_DTR ? 1 : 0) | (port->lines & TIOCM_RTS ? 2 : 0));
}

// MARK: - CDC ACM

enum : uint8_t {
    CDC_SET_LINE_CODING = 0x20,
    CDC_SET_CONTROL_LINE_STATE = 0x22,
    CDC_SEND_BREAK = 0x23,
    CDC_SERIAL_STATE = 0x20,
};

static void send_line_coding(serial_port *port, uint32_t speed) {
    uint8_t coding[7];
    memcpy(coding, &speed, sizeof(speed));
    // 1.5 stop bits take the place of 2 with 5 data bits.
    coding[4] = !(port->attributes.c_cflag & CSTOPB) ? 0 : data_bits(port) == 5 ? 1 : 2;
    coding[5] = parity_of(port);
    coding[6] = data_bits(port);
    serial_request(port, CLASS_INTERFACE_OUT, CDC_SET_LINE_CODING, 0, port->control, coding, sizeof(coding));
}

static void cdc_configure(serial_port *port) {
    send_line_coding(port, (uint32_t)port->attributes.c_ospeed);
}

static void cdc_set_lines(serial_port *port) {
    serial_request(port, CLASS_INTERFACE_OUT, CDC_SET_CONTROL_LINE_STATE, line_bits(port), port->control, nullptr, 0);
}

static void cdc_set_break(serial_port *port, bool enabled) {
    serial_request(port, CLASS_INTERFACE_OUT, CDC_SEND_BREAK, enabled ? UINT16_MAX : 0, port->control, nullptr, 0);
}

static void cdc_start(serial_port *port) {
    // It has no way to report this one.
    port->status = TIOCM_CTS;
    port->notice_size = 0;
}

static void cdc_notified(serial_port *port, const uint8_t *data, size_t size) {
    enum : size_t { HEADER = 8 };

    size = MIN(size, sizeof(port->notice) - port->notice_size);
    memcpy(port->notice + port->notice_size, data, size);
    port->notice_size += size;
    if (port->notice_size < HEADER || port->notice_size < (size_t)HEADER + port->notice[6]) {
        if (port->notice_size == sizeof(port->notice)) {
            port->notice_size = 0;
        }
        return;
    }
    if (port->notice[1] == CDC_SERIAL_STATE && port->notice[6]) {
        uint8_t state = port->notice[HEADER];
        port->status =
            TIOCM_CTS | (state & 0x01 ? TIOCM_CD : 0) | (state & 0x02 ? TIOCM_DSR : 0) | (state & 0x08 ? TIOCM_RI : 0);
    }
    port->notice_size = 0;
}

static const serial_driver cdc = {
    .base = "usbmodem",
    .start = cdc_start,
    .configure = cdc_configure,
    .set_lines = cdc_set_lines,
    .set_break = cdc_set_break,
    .notified = cdc_notified,
};

// MARK: - FTDI

enum : uint8_t {
    FTDI_RESET = 0,
    FTDI_SET_LINES = 1,
    FTDI_SET_FLOW = 2,
    FTDI_SET_SPEED = 3,
    FTDI_SET_DATA = 4,
};

enum : uint32_t {
    FT232A = 0x200,
    FT232B = 0x400,
    FT2232C = 0x500,
    FT232R = 0x600,
    FT_X = 0x1000,
};

// Chips with a single port that predate the others name none.
static uint16_t ftdi_channel(const serial_port *port) {
    bool single = port->type <= FT232B || port->type == FT232R;
    return single ? 0 : port->control + 1;
}

static void ftdi_request(serial_port *port, uint8_t request, uint16_t value, uint16_t index) {
    serial_request(port, VENDOR_OUT, request, value, index | ftdi_channel(port), nullptr, 0);
}

static uint32_t ftdi_divisor(const serial_port *port, uint32_t speed) {
    static const uint8_t fractions[] = {0, 3, 2, 4, 1, 5, 6, 7};
    bool fast = port->type > FT232R && port->type != FT_X && speed >= 1200;
    speed = MIN(MAX(speed, 184U), fast ? 12000000U : 3000000U);
    // In eighths. The clock is the one of the chip divided by what it takes for each bit.
    uint32_t clock = fast ? 96000000 : 24000000;
    uint32_t eighths = (clock + speed / 2) / speed;
    if (port->type <= FT232A) {
        // Has only 0, 1/8, 1/4 and 1/2.
        static const uint8_t supported[] = {0, 1, 2, 2, 4, 4, 4, 8};
        eighths = (eighths & ~7U) + supported[eighths & 7];
    }
    uint32_t divisor = eighths >> 3 | (uint32_t)fractions[eighths & 7] << 14;
    if (divisor == 1) {
        divisor = 0;
    } else if (divisor == (1U << 14 | 1)) {
        divisor = 1;
    }
    return divisor | (fast ? 1U << 17 : 0);
}

static uint16_t ftdi_data(const serial_port *port) {
    return (uint16_t)(MAX(data_bits(port), 7) | parity_of(port) << 8 |
                      (port->attributes.c_cflag & CSTOPB ? 2 : 0) << 11);
}

static void ftdi_start(serial_port *port) {
    ftdi_request(port, FTDI_RESET, 0, 0);
}

static void ftdi_configure(serial_port *port) {
    ftdi_request(port, FTDI_SET_DATA, ftdi_data(port), 0);
    uint32_t divisor = ftdi_divisor(port, (uint32_t)port->attributes.c_ospeed);
    uint16_t high = (uint16_t)(divisor >> 16);
    ftdi_request(port, FTDI_SET_SPEED, (uint16_t)divisor, ftdi_channel(port) ? (uint16_t)(high << 8) : high);
    ftdi_request(port, FTDI_SET_FLOW, 0, hardware_flow(port) ? 1 << 8 : 0);
}

static void ftdi_set_lines(serial_port *port) {
    // The high byte selects the lines.
    ftdi_request(port, FTDI_SET_LINES, 0x0300 | line_bits(port), 0);
}

static void ftdi_set_break(serial_port *port, bool enabled) {
    ftdi_request(port, FTDI_SET_DATA, (uint16_t)(ftdi_data(port) | (enabled ? 1 << 14 : 0)), 0);
}

static void ftdi_flush(serial_port *port, bool input, bool output) {
    // The documentation names these from the perspective of the chip.
    if (input) {
        ftdi_request(port, FTDI_RESET, 2, 0);
    }
    if (output) {
        ftdi_request(port, FTDI_RESET, 1, 0);
    }
}

static void ftdi_received(serial_port *port, const uint8_t *header) {
    uint8_t state = header[0];
    port->status = (state & 0x10 ? TIOCM_CTS : 0) | (state & 0x20 ? TIOCM_DSR : 0) | (state & 0x40 ? TIOCM_RI : 0) |
                   (state & 0x80 ? TIOCM_CD : 0);
}

static const serial_driver ftdi = {
    .base = "usbserial-",
    .header_size = 2,
    .start = ftdi_start,
    .configure = ftdi_configure,
    .set_lines = ftdi_set_lines,
    .set_break = ftdi_set_break,
    .flush = ftdi_flush,
    .received = ftdi_received,
};

// MARK: - Silicon Labs CP210x

enum : uint8_t {
    CP210X_ENABLE = 0x00,
    CP210X_SET_DATA = 0x03,
    CP210X_SET_BREAK = 0x05,
    CP210X_SET_LINES = 0x07,
    CP210X_GET_LINES = 0x08,
    CP210X_PURGE = 0x12,
    CP210X_SET_FLOW = 0x13,
    CP210X_SET_SPEED = 0x1E,
};

static void cp210x_request(serial_port *port, uint8_t request, uint16_t value) {
    serial_request(port, VENDOR_INTERFACE_OUT, request, value, port->control, nullptr, 0);
}

static void cp210x_start(serial_port *port) {
    cp210x_request(port, CP210X_ENABLE, 1);
    port->type = false;
}

static void cp210x_stop(serial_port *port) {
    cp210x_request(port, CP210X_PURGE, 0x000F);
    cp210x_request(port, CP210X_ENABLE, 0);
}

static void cp210x_set_lines(serial_port *port) {
    // The high byte selects the lines.
    cp210x_request(port, CP210X_SET_LINES, line_bits(port) | (hardware_flow(port) ? 0x0100 : 0x0300));
}

static void cp210x_configure(serial_port *port) {
    uint32_t speed = (uint32_t)port->attributes.c_ospeed;
    serial_request(port, VENDOR_INTERFACE_OUT, CP210X_SET_SPEED, 0, port->control, &speed, sizeof(speed));
    cp210x_request(
        port, CP210X_SET_DATA,
        (uint16_t)(data_bits(port) << 8 | parity_of(port) << 4 | (port->attributes.c_cflag & CSTOPB ? 2 : 0)));
    // Some CP2102N mistake one field for another, which is harmless only as long as nobody needs flow control.
    if (hardware_flow(port) || port->type) {
        port->type = hardware_flow(port);
        uint32_t flow[] = {
            (port->lines & TIOCM_DTR ? 1 : 0) | (hardware_flow(port) ? 8 : 0),
            hardware_flow(port)       ? 0x80
            : port->lines & TIOCM_RTS ? 0x40
                                      : 0,
            128,
            128,
        };
        serial_request(port, VENDOR_INTERFACE_OUT, CP210X_SET_FLOW, 0, port->control, flow, sizeof(flow));
    }
}

static void cp210x_set_break(serial_port *port, bool enabled) {
    cp210x_request(port, CP210X_SET_BREAK, enabled);
}

static void cp210x_flush(serial_port *port, bool input, bool output) {
    cp210x_request(port, CP210X_PURGE, (uint16_t)((input ? 0x000A : 0) | (output ? 0x0005 : 0)));
}

static void cp210x_read_status(serial_port *port) {
    serial_query(port, VENDOR_INTERFACE_IN, CP210X_GET_LINES, 0, port->control, 1, ^(const uint8_t *data, size_t size) {
        if (size) {
            port->status = (*data & 0x10 ? TIOCM_CTS : 0) | (*data & 0x20 ? TIOCM_DSR : 0) |
                           (*data & 0x40 ? TIOCM_RI : 0) | (*data & 0x80 ? TIOCM_CD : 0);
        }
    });
}

static const serial_driver cp210x = {
    .base = "usbserial-",
    .start = cp210x_start,
    .stop = cp210x_stop,
    .configure = cp210x_configure,
    .set_lines = cp210x_set_lines,
    .set_break = cp210x_set_break,
    .flush = cp210x_flush,
    .read_status = cp210x_read_status,
};

// MARK: - WCH CH34x

enum : uint8_t {
    CH34X_GET_VERSION = 0x5F,
    CH34X_READ = 0x95,
    CH34X_WRITE = 0x9A,
    CH34X_INITIALIZE = 0xA1,
    CH34X_SET_LINES = 0xA4,
};

// Pairs of registers, and bits of them.
enum : uint16_t {
    CH34X_SPEED = 0x1312,
    CH34X_DATA = 0x2518,
    CH34X_FLOW = 0x2727,
    CH34X_STATUS = 0x0706,
    CH34X_BREAK = 0x1805,

    CH34X_RECEIVE = 0x80,
    CH34X_TRANSMIT = 0x40,
};

// Set in the type of chips that do not support every clock and cannot send a break.
enum : uint32_t { CH34X_LIMITED = 0x100 };

static void ch34x_write(serial_port *port, uint16_t registers, uint16_t value) {
    serial_request(port, VENDOR_OUT, CH34X_WRITE, registers, value, nullptr, 0);
}

static void ch34x_start(serial_port *port) {
    serial_query(port, VENDOR_IN, CH34X_GET_VERSION, 0, 0, 2, ^(const uint8_t *version, size_t version_size) {
        port->type = version_size ? *version : 0x30;
        serial_request(port, VENDOR_OUT, CH34X_INITIALIZE, 0, 0, nullptr, 0);
        serial_query(port, VENDOR_IN, CH34X_READ, CH34X_BREAK & 0xFF, 0, 2, ^(const uint8_t *, size_t size) {
            if (!size) {
                port->type |= CH34X_LIMITED;
            }
        });
    });
}

// The speed is 48 MHz / (2 ^ (12 - 3 * scale - fine) * divisor).
static uint16_t ch34x_speed(const serial_port *port, uint32_t speed) {
    const uint32_t clock = 48000000;
    speed = MIN(MAX(speed, 46U), 3000000U);
    uint32_t fine = 1, scale = 3;
    while (scale && speed <= clock / ((1U << (11 - 3 * scale)) * 512)) {
        --scale;
    }
    uint32_t factor = 1U << (11 - 3 * scale);
    uint32_t divisor = clock / (factor * speed);
    if (divisor < 9 || divisor > 255 || (scale < 3 && port->type & CH34X_LIMITED)) {
        divisor /= 2;
        factor *= 2;
        fine = 0;
    }
    divisor = MAX(divisor, 2U);
    if (16 * (uint64_t)clock / (factor * divisor) - 16 * speed >=
        16 * speed - 16 * (uint64_t)clock / (factor * (divisor + 1))) {
        ++divisor;
    }
    if (fine && divisor % 2 == 0) {
        divisor /= 2;
        fine = 0;
    }
    return (uint16_t)((0x100 - divisor) << 8 | fine << 2 | scale);
}

static uint8_t ch34x_data(const serial_port *port) {
    parity parity = parity_of(port);
    return (uint8_t)(CH34X_RECEIVE | CH34X_TRANSMIT | (data_bits(port) - 5) | (parity ? 0x08 : 0) |
                     (parity == PARITY_EVEN ? 0x10 : 0) | (port->attributes.c_cflag & CSTOPB ? 0x04 : 0));
}

static void ch34x_configure(serial_port *port) {
    uint8_t version = (uint8_t)port->type;
    uint16_t speed = ch34x_speed(port, (uint32_t)port->attributes.c_ospeed);
    // Otherwise the chip waits for a full packet before it sends what it received.
    ch34x_write(port, CH34X_SPEED, version > 0x27 ? speed | 0x80 : speed);
    if (version >= 0x30) {
        ch34x_write(port, CH34X_DATA, ch34x_data(port));
    }
    ch34x_write(port, CH34X_FLOW, hardware_flow(port) ? 0x0101 : 0);
}

static void ch34x_set_lines(serial_port *port) {
    uint8_t lines = (port->lines & TIOCM_DTR ? 0x20 : 0) | (port->lines & TIOCM_RTS ? 0x40 : 0);
    serial_request(port, VENDOR_OUT, CH34X_SET_LINES, (uint16_t)~lines, 0, nullptr, 0);
}

static void ch34x_set_break(serial_port *port, bool enabled) {
    serial_query(port, VENDOR_IN, CH34X_READ, CH34X_BREAK, 0, 2, ^(const uint8_t *data, size_t size) {
        if (size == 2) {
            uint16_t current = (uint16_t)(data[0] | data[1] << 8), bits = CH34X_TRANSMIT << 8 | 1;
            ch34x_write(port, CH34X_BREAK, enabled ? current & (uint16_t)~bits : current | bits);
        }
    });
}

static void ch34x_set_status(serial_port *port, uint8_t inverted) {
    uint8_t state = (uint8_t)~inverted;
    port->status = (state & 0x01 ? TIOCM_CTS : 0) | (state & 0x02 ? TIOCM_DSR : 0) | (state & 0x04 ? TIOCM_RI : 0) |
                   (state & 0x08 ? TIOCM_CD : 0);
}

static void ch34x_read_status(serial_port *port) {
    serial_query(port, VENDOR_IN, CH34X_READ, CH34X_STATUS, 0, 2, ^(const uint8_t *data, size_t size) {
        if (size) {
            ch34x_set_status(port, *data);
        }
    });
}

static const serial_driver ch34x = {
    .base = "usbserial-",
    .start = ch34x_start,
    .configure = ch34x_configure,
    .set_lines = ch34x_set_lines,
    .set_break = ch34x_set_break,
    .read_status = ch34x_read_status,
};

// MARK: - Prolific PL2303

typedef enum : uint32_t {
    PL2303_H,
    PL2303_HX,
    PL2303_HXD,
    PL2303_TA,
    PL2303_TB,
    PL2303_HXN,
} pl2303_type;

static void pl2303_write(serial_port *port, uint16_t address, uint16_t value) {
    serial_request(port, VENDOR_OUT, port->type == PL2303_HXN ? 0x80 : 0x01, address, value, nullptr, 0);
}

static void pl2303_read(serial_port *port, uint16_t address, void (^handler)(const uint8_t *data, size_t size)) {
    serial_query(port, VENDOR_IN, port->type == PL2303_HXN ? 0x81 : 0x01, address, 0, 1, handler);
}

static void pl2303_initialize(serial_port *port) {
    if (port->type == PL2303_HXN) {
        pl2303_write(port, 0x07, 0x03);
        return;
    }
    // Vendors do not document this sequence, in which only the writes matter to the later chips.
    void (^ignore)(const uint8_t *, size_t) = ^(const uint8_t *, size_t) {};
    pl2303_read(port, 0x8484, ignore);
    pl2303_write(port, 0x0404, 0);
    pl2303_read(port, 0x8484, ignore);
    pl2303_read(port, 0x8383, ignore);
    pl2303_read(port, 0x8484, ignore);
    pl2303_write(port, 0x0404, 1);
    pl2303_read(port, 0x8484, ignore);
    pl2303_read(port, 0x8383, ignore);
    pl2303_write(port, 0, 1);
    pl2303_write(port, 1, 0);
    pl2303_write(port, 2, port->type == PL2303_H ? 0x24 : 0x44);
    if (port->type != PL2303_H) {
        pl2303_write(port, 8, 0);
        pl2303_write(port, 9, 0);
    }
}

static void pl2303_start(serial_port *port) {
    const uint8_t *descriptor = port->device->info.descriptor;
    uint16_t usb = (uint16_t)(descriptor[2] | descriptor[3] << 8);
    uint16_t version = (uint16_t)(descriptor[12] | descriptor[13] << 8);
    if (descriptor[4] == 2 || descriptor[7] != 64) {
        port->type = PL2303_H;
    } else if (usb != 0x200) {
        port->type = version == 0x400 ? PL2303_HXD : PL2303_HX;
    } else if (version != 0x300 && version != 0x500) {
        port->type = PL2303_HXN;
    } else {
        // Two generations share these versions, of which only the older one has this register.
        port->type = version == 0x300 ? PL2303_TA : PL2303_TB;
        pl2303_read(port, 0x8080, ^(const uint8_t *, size_t size) {
            if (!size) {
                port->type = PL2303_HXN;
            }
            pl2303_initialize(port);
        });
        return;
    }
    pl2303_initialize(port);
}

static uint32_t pl2303_speed(const serial_port *port, uint32_t speed) {
    static const uint32_t limits[] = {1228800, 6000000, 12000000, 6000000, 12000000, 12000000};
    static const uint32_t direct[] = {75,     150,    300,    600,     1200,    1800,    2400,   3600,   4800,
                                      7200,   9600,   14400,  19200,   28800,   38400,   57600,  115200, 230400,
                                      460800, 614400, 921600, 1228800, 2457600, 3000000, 6000000};
    speed = MIN(MAX(speed, 50U), limits[port->type]);
    bool known = port->type == PL2303_HXN;
    for (size_t index = 0; index < sizeof(direct) / sizeof(*direct); ++index) {
        known |= direct[index] == speed;
    }
    if (known) {
        return speed;
    }
    // Others are 384 MHz / (mantissa * 4 ^ exponent), or 2 ^ exponent with a longer mantissa.
    bool wide = port->type == PL2303_TA || port->type == PL2303_TB;
    uint32_t mantissa = 384000000 / speed, exponent = 0, limit = wide ? 2048 : 512;
    while (mantissa >= limit) {
        mantissa >>= wide ? 1 : 2;
        ++exponent;
    }
    return 1U << 31 | mantissa | (wide ? (exponent & 1) << 16 | (exponent & ~1U) << 12 : exponent << 9);
}

static void pl2303_configure(serial_port *port) {
    send_line_coding(port, pl2303_speed(port, (uint32_t)port->attributes.c_ospeed));
    bool flow = hardware_flow(port);
    if (port->type == PL2303_HXN) {
        pl2303_read(port, 0x0A, ^(const uint8_t *data, size_t size) {
            if (size) {
                pl2303_write(port, 0x0A, (*data & ~0x1C) | (flow ? 0x18 : 0x1C));
            }
        });
    } else {
        pl2303_write(port, 0, !flow ? 0 : port->type == PL2303_H ? 0x41 : 0x61);
    }
}

static void pl2303_notified(serial_port *port, const uint8_t *data, size_t size) {
    enum : size_t { STATE = 8 };

    if (size > STATE) {
        uint8_t state = data[STATE];
        port->status = (state & 0x01 ? TIOCM_CD : 0) | (state & 0x02 ? TIOCM_DSR : 0) | (state & 0x08 ? TIOCM_RI : 0) |
                       (state & 0x80 ? TIOCM_CTS : 0);
    }
}

static const serial_driver pl2303 = {
    .base = "usbserial-",
    .start = pl2303_start,
    .configure = pl2303_configure,
    .set_lines = cdc_set_lines,
    .set_break = cdc_set_break,
    .notified = pl2303_notified,
};

// MARK: - Matching

// The devices that the drivers of macOS and Linux know by their identifiers.
static const struct {
    const serial_driver *driver;
    uint16_t vendor;
    uint16_t first;
    uint16_t last;
    // The first interface that is a serial port. Those before it are for debugging.
    uint8_t interface;
} known[] = {
    {&ftdi, 0x0403, 0x6001, 0x6001, 0},   {&ftdi, 0x0403, 0x6010, 0x6011, 0},   {&ftdi, 0x0403, 0x6014, 0x6015, 0},
    {&ftdi, 0x0403, 0x6040, 0x6049, 0},   {&ftdi, 0x0403, 0x7168, 0x7168, 0},   {&ftdi, 0x0403, 0x87D0, 0x87D0, 1},
    {&ftdi, 0x0403, 0xA6D0, 0xA6D1, 1},   {&ftdi, 0x0403, 0xDA70, 0xDA77, 0},   {&ftdi, 0x0403, 0xF680, 0xF680, 0},
    {&ftdi, 0x0451, 0xFD03, 0xFD03, 0},   {&ftdi, 0x04B4, 0x009B, 0x009B, 0},   {&ftdi, 0x04B4, 0xF900, 0xF900, 1},
    {&ftdi, 0x04B4, 0xF905, 0xF906, 0},   {&ftdi, 0x0A5C, 0x43FA, 0x43FA, 1},   {&ftdi, 0x0A5C, 0x6422, 0x6422, 0},
    {&ftdi, 0x0C52, 0x2101, 0x2101, 0},   {&ftdi, 0x2100, 0x9000, 0x9EFF, 0},   {&ftdi, 0x9E88, 0x9E8F, 0x9E8F, 1},
    {&cp210x, 0x10C4, 0xEA60, 0xEA71, 0}, {&cp210x, 0x10C4, 0xEA7A, 0xEA7B, 0}, {&cp210x, 0x10C4, 0x8000, 0x8FFF, 0},
    {&ch34x, 0x1A86, 0x5523, 0x5523, 0},  {&ch34x, 0x1A86, 0x7522, 0x7523, 0},  {&ch34x, 0x4348, 0x5523, 0x5523, 0},
    {&pl2303, 0x067B, 0x2303, 0x2304, 0}, {&pl2303, 0x067B, 0x23A3, 0x23F3, 0}, {&pl2303, 0x067B, 0xA100, 0xA100, 0},
    {&pl2303, 0x067B, 0xE1F1, 0xE1F1, 0}, {&pl2303, 0x0557, 0x2008, 0x2008, 0},
};

// Returns the interface that carries the data of a function for communication.
static uint8_t cdc_data_interface(const usb_device *device, const usb_interface_descriptor *interface) {
    enum : uint8_t { UNION = 6 };

    size_t size;
    const uint8_t *configuration = usb_configuration(device, &size);
    const usb_descriptor *item = &interface->header;
    while ((item = usb_next_descriptor(configuration, size, item)) && item->type != DESCRIPTOR_INTERFACE) {
        const uint8_t *bytes = (const uint8_t *)item;
        if (item->type == DESCRIPTOR_CLASS_INTERFACE && item->length >= 5 && bytes[2] == UNION &&
            bytes[3] == interface->number) {
            return bytes[4];
        }
    }
    return interface->endpoint_count > 1 ? interface->number : interface->number + 1;
}

bool serial_driver_find(const usb_device *device, const usb_interface_descriptor *interface, serial_match *match) {
    enum : uint8_t { COMMUNICATIONS = 2, ABSTRACT_CONTROL = 2, LAST_PROTOCOL = 6 };

    const uint8_t *descriptor = device->info.descriptor;
    uint16_t vendor = (uint16_t)(descriptor[8] | descriptor[9] << 8);
    uint16_t product = (uint16_t)(descriptor[10] | descriptor[11] << 8);
    *match = (serial_match){
        .control = interface->number,
        .data = interface->number,
        .type = descriptor[12] | (uint32_t)descriptor[13] << 8,
    };
    for (size_t index = 0; index < sizeof(known) / sizeof(*known); ++index) {
        if (vendor == known[index].vendor && product >= known[index].first && product <= known[index].last) {
            match->driver = known[index].driver;
            return interface->number >= known[index].interface;
        }
    }
    if (interface->class == COMMUNICATIONS && interface->subclass == ABSTRACT_CONTROL &&
        interface->protocol <= LAST_PROTOCOL) {
        match->driver = &cdc;
        match->data = cdc_data_interface(device, interface);
        return true;
    }
    return false;
}
