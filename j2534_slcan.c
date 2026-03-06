#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Minimal J2534-1 definitions used by this proxy. */
typedef struct {
    unsigned long ProtocolID;
    unsigned long RxStatus;
    unsigned long TxFlags;
    unsigned long Timestamp;
    unsigned long DataSize;
    unsigned long ExtraDataIndex;
    unsigned char Data[4128];
} PASSTHRU_MSG;

typedef struct {
    unsigned long Parameter;
    unsigned long Value;
} SCONFIG;

typedef struct {
    unsigned long NumOfParams;
    SCONFIG *ConfigPtr;
} SCONFIG_LIST;

#define J2534_API __declspec(dllexport) long WINAPI

/* Protocol IDs */
#define J2534_CAN 0x00000005UL
#define J2534_ISO15765 0x00000006UL

/* Return codes */
#define STATUS_NOERROR 0x00UL
#define ERR_NOT_SUPPORTED 0x01UL
#define ERR_INVALID_CHANNEL_ID 0x02UL
#define ERR_INVALID_PROTOCOL_ID 0x03UL
#define ERR_NULL_PARAMETER 0x04UL
#define ERR_INVALID_IOCTL_VALUE 0x05UL
#define ERR_INVALID_FLAGS 0x06UL
#define ERR_FAILED 0x07UL
#define ERR_DEVICE_NOT_CONNECTED 0x08UL
#define ERR_TIMEOUT 0x09UL
#define ERR_INVALID_MSG 0x0AUL
#define ERR_EXCEEDED_LIMIT 0x0CUL
#define ERR_DEVICE_IN_USE 0x0EUL
#define ERR_INVALID_IOCTL_ID 0x0FUL

/* Message flags (subset) */
#define CAN_29BIT_ID 0x00000100UL

/* Filter types */
#define PASS_FILTER 0x00000001UL
#define BLOCK_FILTER 0x00000002UL
#define FLOW_CONTROL_FILTER 0x00000003UL

/* Ioctl IDs (subset) */
#define GET_CONFIG 0x01UL
#define SET_CONFIG 0x02UL
#define READ_VBATT 0x03UL
#define CLEAR_TX_BUFFER 0x07UL
#define CLEAR_RX_BUFFER 0x08UL

/* Config params (subset) */
#define DATA_RATE 0x01UL

typedef struct {
    CRITICAL_SECTION lock;
    int lock_ready;
    HINSTANCE module;
    HANDLE serial;
    int device_open;
    unsigned long channel_id;
    unsigned long protocol_id;
    unsigned long can_baud;
    unsigned long next_filter_id;
    DWORD serial_baud;
    char com_path[64];
    char last_error[80];
} proxy_state_t;

static proxy_state_t g_state = {0};

static void set_last_errorf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_state.last_error, sizeof(g_state.last_error), fmt, ap);
    g_state.last_error[sizeof(g_state.last_error) - 1] = '\0';
    va_end(ap);
}

static void set_last_error(const char *msg)
{
    snprintf(g_state.last_error, sizeof(g_state.last_error), "%s", msg);
    g_state.last_error[sizeof(g_state.last_error) - 1] = '\0';
}

static uint64_t now_ms(void)
{
    return GetTickCount64();
}

static DWORD remaining_timeout(uint64_t start_ms, unsigned long timeout_ms)
{
    if (timeout_ms == 0UL) {
        return 0UL;
    }

    {
        uint64_t elapsed = now_ms() - start_ms;
        if (elapsed >= (uint64_t)timeout_ms) {
            return 0UL;
        }
        return (DWORD)((uint64_t)timeout_ms - elapsed);
    }
}

static int get_module_directory(char *out, size_t out_size)
{
    DWORD len;
    size_t i;

    if (out == NULL || out_size < 4) {
        return 0;
    }

    len = GetModuleFileNameA(g_state.module, out, (DWORD)out_size);
    if (len == 0 || len >= out_size) {
        return 0;
    }

    for (i = len; i > 0; --i) {
        if (out[i] == '\\' || out[i] == '/') {
            out[i] = '\0';
            return 1;
        }
    }

    return 0;
}

static void normalize_com_path(const char *raw_port, char *out, size_t out_size)
{
    if (raw_port == NULL || out == NULL || out_size == 0) {
        return;
    }

    if (_strnicmp(raw_port, "\\\\.\\", 4) == 0) {
        snprintf(out, out_size, "%s", raw_port);
        out[out_size - 1] = '\0';
        return;
    }

    if (_strnicmp(raw_port, "COM", 3) == 0) {
        snprintf(out, out_size, "\\\\.\\%s", raw_port);
        out[out_size - 1] = '\0';
        return;
    }

    snprintf(out, out_size, "%s", raw_port);
    out[out_size - 1] = '\0';
}

static void load_config(void)
{
    char module_dir[MAX_PATH];
    char ini_path[MAX_PATH];
    char raw_port[64];
    UINT serial_baud;
    UINT can_baud;

    if (get_module_directory(module_dir, sizeof(module_dir))) {
        snprintf(ini_path, sizeof(ini_path), "%s\\j2534_slcan.ini", module_dir);
    } else {
        snprintf(ini_path, sizeof(ini_path), "j2534_slcan.ini");
    }
    ini_path[sizeof(ini_path) - 1] = '\0';

    GetPrivateProfileStringA("slcan", "ComPort", "COM3", raw_port, (DWORD)sizeof(raw_port), ini_path);
    serial_baud = GetPrivateProfileIntA("slcan", "SerialBaud", 115200U, ini_path);
    can_baud = GetPrivateProfileIntA("slcan", "CanBaud", 500000U, ini_path);

    if (serial_baud == 0U) {
        serial_baud = 115200U;
    }
    if (can_baud == 0U) {
        can_baud = 500000U;
    }

    normalize_com_path(raw_port, g_state.com_path, sizeof(g_state.com_path));
    g_state.serial_baud = (DWORD)serial_baud;
    g_state.can_baud = (unsigned long)can_baud;
}

static long serial_open(void)
{
    DCB dcb;
    COMMTIMEOUTS to;

    g_state.serial = CreateFileA(
        g_state.com_path,
        GENERIC_READ | GENERIC_WRITE,
        0,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);

    if (g_state.serial == INVALID_HANDLE_VALUE) {
        set_last_errorf("Failed to open %s", g_state.com_path);
        return ERR_DEVICE_NOT_CONNECTED;
    }

    SetupComm(g_state.serial, 4096, 4096);

    ZeroMemory(&dcb, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(g_state.serial, &dcb)) {
        set_last_error("GetCommState failed");
        CloseHandle(g_state.serial);
        g_state.serial = INVALID_HANDLE_VALUE;
        return ERR_FAILED;
    }

    dcb.BaudRate = g_state.serial_baud;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;

    if (!SetCommState(g_state.serial, &dcb)) {
        set_last_error("SetCommState failed");
        CloseHandle(g_state.serial);
        g_state.serial = INVALID_HANDLE_VALUE;
        return ERR_FAILED;
    }

    ZeroMemory(&to, sizeof(to));
    to.ReadIntervalTimeout = 10;
    to.ReadTotalTimeoutMultiplier = 0;
    to.ReadTotalTimeoutConstant = 10;
    to.WriteTotalTimeoutMultiplier = 0;
    to.WriteTotalTimeoutConstant = 50;

    if (!SetCommTimeouts(g_state.serial, &to)) {
        set_last_error("SetCommTimeouts failed");
        CloseHandle(g_state.serial);
        g_state.serial = INVALID_HANDLE_VALUE;
        return ERR_FAILED;
    }

    PurgeComm(g_state.serial, PURGE_RXABORT | PURGE_RXCLEAR | PURGE_TXABORT | PURGE_TXCLEAR);
    return STATUS_NOERROR;
}

static void serial_close(void)
{
    if (g_state.serial != INVALID_HANDLE_VALUE) {
        CloseHandle(g_state.serial);
        g_state.serial = INVALID_HANDLE_VALUE;
    }
}

static long serial_write_all(const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        DWORD written = 0;
        if (!WriteFile(g_state.serial, buf + off, (DWORD)(len - off), &written, NULL)) {
            set_last_error("WriteFile failed");
            return ERR_FAILED;
        }
        if (written == 0) {
            set_last_error("Write timeout");
            return ERR_TIMEOUT;
        }
        off += (size_t)written;
    }
    return STATUS_NOERROR;
}

static long serial_read_char(char *out_ch, DWORD timeout_ms)
{
    uint64_t start = now_ms();

    if (out_ch == NULL) {
        return ERR_NULL_PARAMETER;
    }

    for (;;) {
        DWORD n = 0;
        char c = 0;
        if (!ReadFile(g_state.serial, &c, 1, &n, NULL)) {
            set_last_error("ReadFile failed");
            return ERR_FAILED;
        }
        if (n == 1) {
            *out_ch = c;
            return STATUS_NOERROR;
        }

        if (timeout_ms == 0UL) {
            return ERR_TIMEOUT;
        }
        if ((now_ms() - start) >= timeout_ms) {
            return ERR_TIMEOUT;
        }
    }
}

static long serial_read_line(char *line, size_t cap, DWORD timeout_ms)
{
    size_t pos = 0;
    uint64_t start = now_ms();

    if (line == NULL || cap < 2) {
        return ERR_NULL_PARAMETER;
    }

    for (;;) {
        char c = 0;
        DWORD left = timeout_ms == 0UL ? 0UL : remaining_timeout(start, timeout_ms);
        long st = serial_read_char(&c, left);

        if (st != STATUS_NOERROR) {
            return st;
        }

        if (c == '\r') {
            line[pos] = '\0';
            return STATUS_NOERROR;
        }
        if (c == '\n') {
            continue;
        }

        if (pos + 1 >= cap) {
            set_last_error("Line too long from adapter");
            return ERR_FAILED;
        }

        line[pos++] = c;
    }
}

static long slcan_send_command(const char *cmd, DWORD timeout_ms)
{
    char wire[64];
    uint64_t start;
    long st;

    if (cmd == NULL) {
        return ERR_NULL_PARAMETER;
    }

    snprintf(wire, sizeof(wire), "%s\r", cmd);
    wire[sizeof(wire) - 1] = '\0';
    st = serial_write_all(wire, strlen(wire));
    if (st != STATUS_NOERROR) {
        return st;
    }

    start = now_ms();
    for (;;) {
        char c = 0;
        DWORD left = timeout_ms == 0UL ? 0UL : remaining_timeout(start, timeout_ms);
        st = serial_read_char(&c, left);
        if (st != STATUS_NOERROR) {
            return st;
        }

        if (c == '\r') {
            return STATUS_NOERROR;
        }
        if (c == '\a') {
            set_last_errorf("Adapter rejected command: %s", cmd);
            return ERR_FAILED;
        }
    }
}

static int slcan_baud_cmd(unsigned long baud, char out[3])
{
    char code = 0;
    switch (baud) {
        case 5000UL: code = 'D'; break;
        case 10000UL: code = '0'; break;
        case 20000UL: code = '1'; break;
        case 50000UL: code = '2'; break;
        case 33333UL: code = 'C'; break;
        case 62500UL: code = 'B'; break;
        case 75000UL: code = 'A'; break;
        case 83333UL: code = '9'; break;
        case 100000UL: code = '3'; break;
        case 125000UL: code = '4'; break;
        case 250000UL: code = '5'; break;
        case 500000UL: code = '6'; break;
        case 800000UL: code = '7'; break;
        case 1000000UL: code = '8'; break;
        default: return 0;
    }

    out[0] = 'S';
    out[1] = code;
    out[2] = '\0';
    return 1;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int hex_to_u32(const char *s, size_t n, unsigned long *out)
{
    size_t i;
    unsigned long v = 0;
    if (s == NULL || out == NULL || n == 0 || n > 8) return 0;

    for (i = 0; i < n; ++i) {
        int h = hex_nibble(s[i]);
        if (h < 0) return 0;
        v = (v << 4) | (unsigned long)h;
    }

    *out = v;
    return 1;
}

static int parse_slcan_line(const char *line, PASSTHRU_MSG *msg, unsigned long protocol_id)
{
    size_t len;
    unsigned long id = 0;
    int extended = 0;
    int rtr = 0;
    int dlc = 0;
    size_t pos = 0;
    size_t i;

    if (line == NULL || msg == NULL) return 0;

    len = strlen(line);
    if (len < 5) return 0;

    switch (line[0]) {
        case 't': extended = 0; rtr = 0; break;
        case 'T': extended = 1; rtr = 0; break;
        case 'r': extended = 0; rtr = 1; break;
        case 'R': extended = 1; rtr = 1; break;
        default: return 0;
    }

    pos = 1;
    if (extended) {
        if (len < 10) return 0;
        if (!hex_to_u32(&line[pos], 8, &id)) return 0;
        pos += 8;
    } else {
        if (len < 5) return 0;
        if (!hex_to_u32(&line[pos], 3, &id)) return 0;
        pos += 3;
    }

    {
        int n = hex_nibble(line[pos]);
        if (n < 0 || n > 8) return 0;
        dlc = n;
        pos += 1;
    }

    if (!rtr) {
        if (len != pos + ((size_t)dlc * 2U)) return 0;
    } else {
        /* Some adapters include no data in RTR lines. */
        if (len != pos && len != pos + ((size_t)dlc * 2U)) return 0;
    }

    ZeroMemory(msg, sizeof(*msg));
    msg->ProtocolID = protocol_id;
    msg->RxStatus = extended ? CAN_29BIT_ID : 0UL;
    msg->TxFlags = 0UL;
    msg->Timestamp = GetTickCount();
    msg->DataSize = 4UL + (unsigned long)(rtr ? 0 : dlc);
    msg->ExtraDataIndex = 0UL;

    msg->Data[0] = (unsigned char)((id >> 24) & 0xFF);
    msg->Data[1] = (unsigned char)((id >> 16) & 0xFF);
    msg->Data[2] = (unsigned char)((id >> 8) & 0xFF);
    msg->Data[3] = (unsigned char)(id & 0xFF);

    if (!rtr) {
        for (i = 0; i < (size_t)dlc; ++i) {
            int hi = hex_nibble(line[pos + (i * 2)]);
            int lo = hex_nibble(line[pos + (i * 2) + 1]);
            if (hi < 0 || lo < 0) return 0;
            msg->Data[4 + i] = (unsigned char)((hi << 4) | lo);
        }
    }

    return 1;
}

static char hex_u(unsigned int n)
{
    return (char)(n < 10U ? ('0' + n) : ('A' + (n - 10U)));
}

static long encode_slcan_tx(const PASSTHRU_MSG *msg, char *out, size_t cap)
{
    unsigned long id;
    unsigned long payload_len;
    int extended;
    size_t p = 0;
    size_t i;
    int width;
    int shift;

    if (msg == NULL || out == NULL || cap < 8) {
        return ERR_NULL_PARAMETER;
    }
    if (msg->DataSize < 4UL) {
        set_last_error("DataSize must be at least 4 bytes (CAN ID)");
        return ERR_INVALID_MSG;
    }

    payload_len = msg->DataSize - 4UL;
    if (payload_len > 8UL) {
        set_last_error("Only classic CAN (8-byte payload max) is supported");
        return ERR_INVALID_MSG;
    }

    id = ((unsigned long)msg->Data[0] << 24) |
         ((unsigned long)msg->Data[1] << 16) |
         ((unsigned long)msg->Data[2] << 8) |
         (unsigned long)msg->Data[3];

    extended = ((msg->TxFlags & CAN_29BIT_ID) != 0UL) || (id > 0x7FFUL);
    if (!extended && id > 0x7FFUL) {
        return ERR_INVALID_MSG;
    }
    if (extended && id > 0x1FFFFFFFUL) {
        return ERR_INVALID_MSG;
    }

    out[p++] = extended ? 'T' : 't';
    width = extended ? 8 : 3;
    shift = (width - 1) * 4;
    while (shift >= 0) {
        out[p++] = hex_u((unsigned int)((id >> shift) & 0xFUL));
        shift -= 4;
    }

    out[p++] = hex_u((unsigned int)payload_len);
    for (i = 0; i < payload_len; ++i) {
        unsigned char b = msg->Data[4 + i];
        out[p++] = hex_u((unsigned int)((b >> 4) & 0x0F));
        out[p++] = hex_u((unsigned int)(b & 0x0F));
    }

    if (p + 1 >= cap) {
        return ERR_FAILED;
    }
    out[p] = '\0';
    return STATUS_NOERROR;
}

static long read_one_can_frame(PASSTHRU_MSG *msg, DWORD timeout_ms, unsigned long protocol_id)
{
    char line[96];
    uint64_t start = now_ms();

    for (;;) {
        long st = serial_read_line(line, sizeof(line), timeout_ms == 0UL ? 0UL : remaining_timeout(start, timeout_ms));
        if (st != STATUS_NOERROR) {
            return st;
        }

        if (parse_slcan_line(line, msg, protocol_id)) {
            return STATUS_NOERROR;
        }

        if (timeout_ms == 0UL) {
            return ERR_TIMEOUT;
        }
    }
}

static int is_device_valid(unsigned long device_id)
{
    return g_state.device_open && device_id == 1UL;
}

static int is_channel_valid(unsigned long channel_id)
{
    return is_device_valid(1UL) && g_state.channel_id == channel_id && channel_id == 1UL;
}

J2534_API PassThruOpen(void *pName, unsigned long *pDeviceID)
{
    long st;
    (void)pName;

    if (pDeviceID == NULL) {
        return ERR_NULL_PARAMETER;
    }

    EnterCriticalSection(&g_state.lock);

    if (g_state.device_open) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Device already open");
        return ERR_DEVICE_IN_USE;
    }

    load_config();
    st = serial_open();
    if (st != STATUS_NOERROR) {
        LeaveCriticalSection(&g_state.lock);
        return st;
    }

    g_state.device_open = 1;
    g_state.channel_id = 0;
    g_state.protocol_id = 0;
    g_state.next_filter_id = 1;
    *pDeviceID = 1UL;

    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruClose(unsigned long DeviceID)
{
    EnterCriticalSection(&g_state.lock);

    if (!is_device_valid(DeviceID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid device ID");
        return ERR_DEVICE_NOT_CONNECTED;
    }

    if (g_state.channel_id != 0UL) {
        (void)slcan_send_command("C", 300);
    }

    serial_close();
    g_state.device_open = 0;
    g_state.channel_id = 0;
    g_state.protocol_id = 0;

    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruConnect(
    unsigned long DeviceID,
    unsigned long ProtocolID,
    unsigned long Flags,
    unsigned long BaudRate,
    unsigned long *pChannelID)
{
    char baud_cmd[3];
    long st;
    unsigned long use_baud;

    (void)Flags;

    if (pChannelID == NULL) {
        return ERR_NULL_PARAMETER;
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_device_valid(DeviceID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Device not open");
        return ERR_DEVICE_NOT_CONNECTED;
    }

    if (g_state.channel_id != 0UL) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Only one channel is supported");
        return ERR_EXCEEDED_LIMIT;
    }

    if (ProtocolID != J2534_CAN && ProtocolID != J2534_ISO15765) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Only CAN/ISO15765 protocol IDs are supported");
        return ERR_INVALID_PROTOCOL_ID;
    }

    use_baud = (BaudRate == 0UL) ? g_state.can_baud : BaudRate;
    if (!slcan_baud_cmd(use_baud, baud_cmd)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Unsupported CAN bitrate for SLCAN (use one of 10k..1M standard rates)");
        return ERR_NOT_SUPPORTED;
    }

    (void)slcan_send_command("C", 300);
    st = slcan_send_command(baud_cmd, 800);
    if (st != STATUS_NOERROR) {
        LeaveCriticalSection(&g_state.lock);
        return st;
    }

    st = slcan_send_command("O", 800);
    if (st != STATUS_NOERROR) {
        LeaveCriticalSection(&g_state.lock);
        return st;
    }

    g_state.channel_id = 1UL;
    g_state.protocol_id = ProtocolID;
    g_state.can_baud = use_baud;
    *pChannelID = 1UL;

    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruDisconnect(unsigned long ChannelID)
{
    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        return ERR_INVALID_CHANNEL_ID;
    }

    (void)slcan_send_command("C", 500);
    g_state.channel_id = 0UL;
    g_state.protocol_id = 0UL;

    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruReadMsgs(
    unsigned long ChannelID,
    PASSTHRU_MSG *pMsg,
    unsigned long *pNumMsgs,
    unsigned long Timeout)
{
    uint64_t start;
    unsigned long want;
    unsigned long got = 0;
    long st = STATUS_NOERROR;

    if (pMsg == NULL || pNumMsgs == NULL) {
        return ERR_NULL_PARAMETER;
    }
    want = *pNumMsgs;
    if (want == 0UL) {
        return ERR_INVALID_MSG;
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        return ERR_INVALID_CHANNEL_ID;
    }

    start = now_ms();
    while (got < want) {
        DWORD left = Timeout == 0UL ? 0UL : remaining_timeout(start, Timeout);
        st = read_one_can_frame(&pMsg[got], left, g_state.protocol_id == 0UL ? J2534_CAN : g_state.protocol_id);
        if (st == ERR_TIMEOUT) {
            if (got > 0UL) {
                *pNumMsgs = got;
                LeaveCriticalSection(&g_state.lock);
                return STATUS_NOERROR;
            }
            *pNumMsgs = 0UL;
            LeaveCriticalSection(&g_state.lock);
            return ERR_TIMEOUT;
        }
        if (st != STATUS_NOERROR) {
            *pNumMsgs = got;
            LeaveCriticalSection(&g_state.lock);
            return st;
        }
        got++;
        if (Timeout == 0UL) {
            break;
        }
    }

    *pNumMsgs = got;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruWriteMsgs(
    unsigned long ChannelID,
    PASSTHRU_MSG *pMsg,
    unsigned long *pNumMsgs,
    unsigned long Timeout)
{
    uint64_t start;
    unsigned long want;
    unsigned long sent = 0;
    long st = STATUS_NOERROR;

    if (pMsg == NULL || pNumMsgs == NULL) {
        return ERR_NULL_PARAMETER;
    }
    want = *pNumMsgs;
    if (want == 0UL) {
        return ERR_INVALID_MSG;
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        return ERR_INVALID_CHANNEL_ID;
    }

    start = now_ms();
    while (sent < want) {
        char frame[40];
        DWORD left = Timeout == 0UL ? 0UL : remaining_timeout(start, Timeout);

        st = encode_slcan_tx(&pMsg[sent], frame, sizeof(frame));
        if (st != STATUS_NOERROR) {
            *pNumMsgs = sent;
            LeaveCriticalSection(&g_state.lock);
            return st;
        }

        st = slcan_send_command(frame, left);
        if (st != STATUS_NOERROR) {
            *pNumMsgs = sent;
            LeaveCriticalSection(&g_state.lock);
            return st;
        }

        sent++;
        if (Timeout == 0UL) {
            break;
        }
    }

    *pNumMsgs = sent;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruStartPeriodicMsg(
    unsigned long ChannelID,
    PASSTHRU_MSG *pMsg,
    unsigned long *pMsgID,
    unsigned long TimeInterval)
{
    (void)ChannelID;
    (void)pMsg;
    (void)pMsgID;
    (void)TimeInterval;
    set_last_error("Periodic messages are not supported");
    return ERR_NOT_SUPPORTED;
}

J2534_API PassThruStopPeriodicMsg(unsigned long ChannelID, unsigned long MsgID)
{
    (void)ChannelID;
    (void)MsgID;
    set_last_error("Periodic messages are not supported");
    return ERR_NOT_SUPPORTED;
}

J2534_API PassThruStartMsgFilter(
    unsigned long ChannelID,
    unsigned long FilterType,
    PASSTHRU_MSG *pMaskMsg,
    PASSTHRU_MSG *pPatternMsg,
    PASSTHRU_MSG *pFlowControlMsg,
    unsigned long *pFilterID)
{
    (void)pFlowControlMsg;

    if (pFilterID == NULL || pMaskMsg == NULL || pPatternMsg == NULL) {
        return ERR_NULL_PARAMETER;
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        return ERR_INVALID_CHANNEL_ID;
    }

    if (FilterType != PASS_FILTER && FilterType != BLOCK_FILTER && FilterType != FLOW_CONTROL_FILTER) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Unsupported filter type");
        return ERR_NOT_SUPPORTED;
    }

    *pFilterID = g_state.next_filter_id++;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruStopMsgFilter(unsigned long ChannelID, unsigned long FilterID)
{
    (void)FilterID;

    EnterCriticalSection(&g_state.lock);
    if (!is_channel_valid(ChannelID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        return ERR_INVALID_CHANNEL_ID;
    }
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruSetProgrammingVoltage(unsigned long DeviceID, unsigned long PinNumber, unsigned long Voltage)
{
    (void)DeviceID;
    (void)PinNumber;
    (void)Voltage;
    set_last_error("Programming voltage control is not supported");
    return ERR_NOT_SUPPORTED;
}

J2534_API PassThruReadVersion(
    unsigned long DeviceID,
    char *pFirmwareVersion,
    char *pDllVersion,
    char *pApiVersion)
{
    if (pFirmwareVersion == NULL || pDllVersion == NULL || pApiVersion == NULL) {
        return ERR_NULL_PARAMETER;
    }

    EnterCriticalSection(&g_state.lock);
    if (!is_device_valid(DeviceID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Device not open");
        return ERR_DEVICE_NOT_CONNECTED;
    }

    lstrcpynA(pFirmwareVersion, "SLCAN", 80);
    lstrcpynA(pDllVersion, "1.0.0", 80);
    lstrcpynA(pApiVersion, "04.04", 80);

    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruGetLastError(char *pErrorDescription)
{
    if (pErrorDescription == NULL) {
        return ERR_NULL_PARAMETER;
    }
    lstrcpynA(pErrorDescription, g_state.last_error, 80);
    return STATUS_NOERROR;
}

J2534_API PassThruIoctl(
    unsigned long ChannelID,
    unsigned long IoctlID,
    void *pInput,
    void *pOutput)
{
    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        return ERR_INVALID_CHANNEL_ID;
    }

    switch (IoctlID) {
        case CLEAR_RX_BUFFER:
            if (!PurgeComm(g_state.serial, PURGE_RXABORT | PURGE_RXCLEAR)) {
                LeaveCriticalSection(&g_state.lock);
                set_last_error("Failed to clear RX buffer");
                return ERR_FAILED;
            }
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            return STATUS_NOERROR;

        case CLEAR_TX_BUFFER:
            if (!PurgeComm(g_state.serial, PURGE_TXABORT | PURGE_TXCLEAR)) {
                LeaveCriticalSection(&g_state.lock);
                set_last_error("Failed to clear TX buffer");
                return ERR_FAILED;
            }
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            return STATUS_NOERROR;

        case READ_VBATT:
            if (pOutput == NULL) {
                LeaveCriticalSection(&g_state.lock);
                return ERR_NULL_PARAMETER;
            }
            *((unsigned long *)pOutput) = 12000UL;
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            return STATUS_NOERROR;

        case GET_CONFIG:
        {
            unsigned long i;
            SCONFIG_LIST *cfg = (SCONFIG_LIST *)pInput;
            if (cfg == NULL || cfg->ConfigPtr == NULL) {
                LeaveCriticalSection(&g_state.lock);
                return ERR_NULL_PARAMETER;
            }

            for (i = 0; i < cfg->NumOfParams; ++i) {
                if (cfg->ConfigPtr[i].Parameter == DATA_RATE) {
                    cfg->ConfigPtr[i].Value = g_state.can_baud;
                } else {
                    LeaveCriticalSection(&g_state.lock);
                    set_last_error("Unsupported config parameter");
                    return ERR_NOT_SUPPORTED;
                }
            }
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            return STATUS_NOERROR;
        }

        case SET_CONFIG:
        {
            unsigned long i;
            SCONFIG_LIST *cfg = (SCONFIG_LIST *)pInput;
            if (cfg == NULL || cfg->ConfigPtr == NULL) {
                LeaveCriticalSection(&g_state.lock);
                return ERR_NULL_PARAMETER;
            }

            for (i = 0; i < cfg->NumOfParams; ++i) {
                if (cfg->ConfigPtr[i].Parameter == DATA_RATE) {
                    g_state.can_baud = cfg->ConfigPtr[i].Value;
                } else {
                    LeaveCriticalSection(&g_state.lock);
                    set_last_error("Unsupported config parameter");
                    return ERR_NOT_SUPPORTED;
                }
            }
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            return STATUS_NOERROR;
        }

        default:
            LeaveCriticalSection(&g_state.lock);
            set_last_error("Unsupported Ioctl ID");
            return ERR_INVALID_IOCTL_ID;
    }
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved)
{
    (void)lpReserved;

    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            g_state.module = hinstDLL;
            g_state.serial = INVALID_HANDLE_VALUE;
            g_state.device_open = 0;
            g_state.channel_id = 0;
            g_state.protocol_id = 0;
            g_state.can_baud = 500000UL;
            g_state.serial_baud = 115200UL;
            g_state.next_filter_id = 1UL;
            snprintf(g_state.com_path, sizeof(g_state.com_path), "\\\\.\\COM3");
            g_state.com_path[sizeof(g_state.com_path) - 1] = '\0';
            snprintf(g_state.last_error, sizeof(g_state.last_error), "No error");
            g_state.last_error[sizeof(g_state.last_error) - 1] = '\0';
            InitializeCriticalSection(&g_state.lock);
            g_state.lock_ready = 1;
            break;

        case DLL_PROCESS_DETACH:
            if (g_state.serial != INVALID_HANDLE_VALUE) {
                CloseHandle(g_state.serial);
                g_state.serial = INVALID_HANDLE_VALUE;
            }
            if (g_state.lock_ready) {
                DeleteCriticalSection(&g_state.lock);
                g_state.lock_ready = 0;
            }
            break;
    }

    return TRUE;
}
