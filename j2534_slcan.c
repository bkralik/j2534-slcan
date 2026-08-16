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

/* Logging */
#define LOG_LEVEL_OFF 0
#define LOG_LEVEL_ERROR 1
#define LOG_LEVEL_WARN 2
#define LOG_LEVEL_INFO 3
#define LOG_LEVEL_DEBUG 4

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
#define ISO15765_FRAME_PAD 0x00000040UL

/* Some quiet vehicle buses reject the first frame used to wake the network. */
#define SLCAN_REJECT_RETRY_DELAY_MS 50UL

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
#define ISO15765_BS 0x1EUL
#define ISO15765_STMIN 0x1FUL

#define MAX_FILTERS 128U
#define FILTER_DATA_MAX 16U
#define SLCAN_LINE_MAX 96U
#define SLCAN_RX_QUEUE_CAPACITY 64U
#define MAX_PERIODIC_MSGS 16U

typedef struct {
    int active;
    unsigned long id;
    unsigned long type;
    unsigned long mask_size;
    unsigned long pattern_size;
    unsigned long flow_size;
    unsigned long flow_tx_flags;
    unsigned char mask[FILTER_DATA_MAX];
    unsigned char pattern[FILTER_DATA_MAX];
    unsigned char flow[FILTER_DATA_MAX];
} msg_filter_t;

typedef struct {
    int active;
    unsigned long id;
    unsigned long interval_ms;
    uint64_t next_due_ms;
    PASSTHRU_MSG msg;
} periodic_msg_t;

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
    msg_filter_t filters[MAX_FILTERS];
    unsigned long iso15765_bs;
    unsigned long iso15765_stmin;
    char rx_lines[SLCAN_RX_QUEUE_CAPACITY][SLCAN_LINE_MAX];
    unsigned int rx_line_head;
    unsigned int rx_line_count;
    HANDLE periodic_thread;
    HANDLE periodic_wake_event;
    int periodic_shutdown;
    unsigned long next_periodic_id;
    periodic_msg_t periodic_msgs[MAX_PERIODIC_MSGS];
    DWORD serial_baud;
    char com_path[64];
    char last_error[80];
    int log_level;
    char log_file[MAX_PATH];
} proxy_state_t;

static proxy_state_t g_state = {0};

static void stop_periodic_worker(void);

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

static void load_log_settings(const char *module_dir, const char *ini_path);

static const char *log_level_name(int level)
{
    switch (level) {
        case LOG_LEVEL_ERROR: return "ERROR";
        case LOG_LEVEL_WARN: return "WARN";
        case LOG_LEVEL_INFO: return "INFO";
        case LOG_LEVEL_DEBUG: return "DEBUG";
        default: return "OFF";
    }
}

static int is_absolute_path(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return 0;
    }

    if (path[0] == '\\' || path[0] == '/') {
        return 1;
    }
    if ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) {
        return (path[1] == ':') && (path[2] == '\\' || path[2] == '/');
    }
    return 0;
}

static void resolve_log_file_path(const char *module_dir, const char *raw_path, char *out, size_t out_size)
{
    if (out == NULL || out_size < 2) {
        return;
    }

    if (raw_path == NULL || raw_path[0] == '\0') {
        if (module_dir != NULL && module_dir[0] != '\0') {
            snprintf(out, out_size, "%s\\j2534_slcan.log", module_dir);
        } else {
            snprintf(out, out_size, "j2534_slcan.log");
        }
        out[out_size - 1] = '\0';
        return;
    }

    if (is_absolute_path(raw_path)) {
        snprintf(out, out_size, "%s", raw_path);
        out[out_size - 1] = '\0';
        return;
    }

    if (module_dir != NULL && module_dir[0] != '\0' && module_dir[0] != '\\') {
        snprintf(out, out_size, "%s\\%s", module_dir, raw_path);
    } else {
        snprintf(out, out_size, "%s", raw_path);
    }
    out[out_size - 1] = '\0';
}

static void log_message(int level, const char *func, const char *fmt, ...)
{
    SYSTEMTIME st;
    FILE *fp = NULL;
    char msg[1024];
    char line[1200];
    va_list ap;

    if (level <= LOG_LEVEL_OFF || g_state.log_level < level) {
        return;
    }
    if (!g_state.log_file[0]) {
        return;
    }

    if (g_state.lock_ready) {
        EnterCriticalSection(&g_state.lock);
    }

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    msg[sizeof(msg) - 1] = '\0';

    if (fopen_s(&fp, g_state.log_file, "ab") != 0 || fp == NULL) {
        if (g_state.lock_ready) {
            LeaveCriticalSection(&g_state.lock);
        }
        return;
    }

    GetLocalTime(&st);
    snprintf(line, sizeof(line),
             "[%04d-%02d-%02d %02d:%02d:%02d.%03d][%s][%s] %s\r\n",
             st.wYear,
             st.wMonth,
             st.wDay,
             st.wHour,
             st.wMinute,
             st.wSecond,
             st.wMilliseconds,
             log_level_name(level),
             func ? func : "unknown",
             msg);
    line[sizeof(line) - 1] = '\0';

    fputs(line, fp);
    fclose(fp);

    if (g_state.lock_ready) {
        LeaveCriticalSection(&g_state.lock);
    }
}

static void log_result(const char *func, long status, const char *context)
{
    int level = (status == STATUS_NOERROR) ? LOG_LEVEL_DEBUG : LOG_LEVEL_ERROR;
    if (context != NULL) {
        log_message(level, func, "return=%ld, %s", status, context);
    } else {
        log_message(level, func, "return=%ld", status);
    }
}

static void log_data_bytes(const char *func, const char *label, const unsigned char *bytes, unsigned long len)
{
    unsigned long offset;
    const unsigned long chunk_size = 24UL;
    char line[1536];

    if (g_state.log_level < LOG_LEVEL_DEBUG) {
        return;
    }

    if (bytes == NULL) {
        log_message(LOG_LEVEL_DEBUG, func, "%s=<null>", label ? label : "data");
        return;
    }

    for (offset = 0; offset < len; offset += chunk_size) {
        unsigned long chunk;
        size_t pos = 0;
        unsigned long i;
        char range_start[20];
        char range_end[20];
        chunk = (len - offset);
        if (chunk > chunk_size) {
            chunk = chunk_size;
        }

        snprintf(range_start, sizeof(range_start), "%lu", (unsigned long)offset);
        if (chunk > 0UL) {
            snprintf(range_end, sizeof(range_end), "%lu", (unsigned long)(offset + chunk - 1UL));
        } else {
            snprintf(range_end, sizeof(range_end), "%lu", (unsigned long)offset);
        }

        for (i = 0; i < chunk; ++i) {
            if (pos + 3 >= sizeof(line)) {
                break;
            }
            pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "%02X ", (unsigned int)bytes[offset + i]);
            if (pos >= sizeof(line)) {
                break;
            }
        }
        if (pos > 0 && line[pos - 1] == ' ') {
            line[pos - 1] = '\0';
        } else {
            line[pos] = '\0';
        }
        log_message(LOG_LEVEL_DEBUG, func, "%s[%s..%s]=%s",
                    label ? label : "data",
                    range_start,
                    range_end,
                    line[0] == '\0' ? "<empty>" : line);
    }

    if (len == 0UL) {
        log_message(LOG_LEVEL_DEBUG, func, "%s=<empty>", label ? label : "data");
    }
}

static void log_passthru_msg(const char *func, const char *label, unsigned long idx, const PASSTHRU_MSG *msg)
{
    unsigned long size;

    if (g_state.log_level < LOG_LEVEL_DEBUG) {
        return;
    }

    if (msg == NULL) {
        log_message(LOG_LEVEL_DEBUG, func, "%s[%lu]=<null>", label ? label : "msg", idx);
        return;
    }

    log_message(LOG_LEVEL_DEBUG,
                func,
                "%s[%lu]: ProtocolID=%lu RxStatus=%lu TxFlags=%lu Timestamp=%lu DataSize=%lu ExtraDataIndex=%lu",
                label ? label : "msg",
                idx,
                msg->ProtocolID,
                msg->RxStatus,
                msg->TxFlags,
                msg->Timestamp,
                msg->DataSize,
                msg->ExtraDataIndex);

    size = msg->DataSize;
    if (size > sizeof(msg->Data)) {
        size = (unsigned long)sizeof(msg->Data);
    }
    log_data_bytes(func, "Data", msg->Data, size);
}

static void log_sconfig_list(const char *func, const char *label, const SCONFIG_LIST *cfg)
{
    unsigned long i;

    if (g_state.log_level < LOG_LEVEL_DEBUG) {
        return;
    }

    if (cfg == NULL) {
        log_message(LOG_LEVEL_DEBUG, func, "%s=<null>", label ? label : "cfg");
        return;
    }

    log_message(LOG_LEVEL_DEBUG, func, "%s: NumOfParams=%lu", label ? label : "cfg", cfg->NumOfParams);
    if (cfg->ConfigPtr == NULL) {
        log_message(LOG_LEVEL_DEBUG, func, "%s.ConfigPtr=<null>", label ? label : "cfg");
        return;
    }

    for (i = 0; i < cfg->NumOfParams; ++i) {
        if (cfg->ConfigPtr[i].Parameter == DATA_RATE) {
            log_message(LOG_LEVEL_DEBUG, func, "  [%lu] Parameter=DATA_RATE Value=%lu", i, cfg->ConfigPtr[i].Value);
        } else {
            log_message(LOG_LEVEL_DEBUG, func, "  [%lu] Parameter=0x%08lX Value=%lu", i, cfg->ConfigPtr[i].Parameter, cfg->ConfigPtr[i].Value);
        }
    }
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
    char log_module_dir[MAX_PATH];
    char raw_port[64];
    UINT serial_baud;
    UINT can_baud;

    if (get_module_directory(module_dir, sizeof(module_dir))) {
        snprintf(ini_path, sizeof(ini_path), "%s\\j2534_slcan.ini", module_dir);
        snprintf(log_module_dir, sizeof(log_module_dir), "%s", module_dir);
    } else {
        snprintf(ini_path, sizeof(ini_path), "j2534_slcan.ini");
        log_module_dir[0] = '\0';
    }
    ini_path[sizeof(ini_path) - 1] = '\0';
    log_module_dir[sizeof(log_module_dir) - 1] = '\0';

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

    load_log_settings(log_module_dir, ini_path);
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

static void clear_rx_line_queue(void)
{
    g_state.rx_line_head = 0U;
    g_state.rx_line_count = 0U;
}

static int queue_rx_line(const char *line)
{
    unsigned int tail;

    if (line == NULL || line[0] == '\0') {
        return 0;
    }
    if (g_state.rx_line_count >= SLCAN_RX_QUEUE_CAPACITY) {
        log_message(LOG_LEVEL_WARN, "SLCAN", "dropping received frame because the interleaved RX queue is full");
        return 0;
    }

    tail = (g_state.rx_line_head + g_state.rx_line_count) % SLCAN_RX_QUEUE_CAPACITY;
    snprintf(g_state.rx_lines[tail], SLCAN_LINE_MAX, "%s", line);
    g_state.rx_lines[tail][SLCAN_LINE_MAX - 1U] = '\0';
    g_state.rx_line_count++;
    return 1;
}

static int pop_rx_line(char *line, size_t cap)
{
    if (line == NULL || cap < 2U || g_state.rx_line_count == 0U) {
        return 0;
    }

    snprintf(line, cap, "%s", g_state.rx_lines[g_state.rx_line_head]);
    line[cap - 1U] = '\0';
    g_state.rx_line_head = (g_state.rx_line_head + 1U) % SLCAN_RX_QUEUE_CAPACITY;
    g_state.rx_line_count--;
    return 1;
}

static long slcan_send_command(const char *cmd, DWORD timeout_ms)
{
    char wire[64];
    char line[SLCAN_LINE_MAX];
    size_t line_pos = 0U;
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

        if (c == '\a') {
            set_last_errorf("Adapter rejected command: %s", cmd);
            return ERR_FAILED;
        }
        if (c == '\n') {
            continue;
        }
        if (c == '\r') {
            if (line_pos == 0U) {
                return STATUS_NOERROR;
            }

            line[line_pos] = '\0';
            if (line[0] == 't' || line[0] == 'T' || line[0] == 'r' || line[0] == 'R') {
                (void)queue_rx_line(line);
                log_message(LOG_LEVEL_DEBUG, "SLCAN", "queued CAN frame interleaved with command acknowledgement: %s", line);
            } else {
                log_message(LOG_LEVEL_DEBUG, "SLCAN", "ignored non-acknowledgement adapter line: %s", line);
            }
            line_pos = 0U;
            continue;
        }

        if (line_pos + 1U < sizeof(line)) {
            line[line_pos++] = c;
        } else {
            line_pos = 0U;
            log_message(LOG_LEVEL_WARN, "SLCAN", "discarded overlong adapter line while awaiting acknowledgement");
        }
    }
}

static int slcan_command_was_rejected(const char *cmd)
{
    char expected[sizeof(g_state.last_error)];

    if (cmd == NULL) {
        return 0;
    }

    snprintf(expected, sizeof(expected), "Adapter rejected command: %s", cmd);
    expected[sizeof(expected) - 1] = '\0';
    return strcmp(g_state.last_error, expected) == 0;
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

static void load_log_settings(const char *module_dir, const char *ini_path)
{
    char raw_log_file[MAX_PATH];
    UINT log_level;

    if (ini_path == NULL) {
        g_state.log_level = LOG_LEVEL_OFF;
        g_state.log_file[0] = '\0';
        return;
    }

    log_level = GetPrivateProfileIntA("slcan", "LogLevel", LOG_LEVEL_OFF, ini_path);
    if (log_level > LOG_LEVEL_DEBUG) {
        log_level = LOG_LEVEL_DEBUG;
    }

    g_state.log_level = (int)log_level;
    if (log_level == LOG_LEVEL_OFF) {
        g_state.log_file[0] = '\0';
        return;
    }

    GetPrivateProfileStringA("slcan", "LogFile", "", raw_log_file, (DWORD)sizeof(raw_log_file), ini_path);
    resolve_log_file_path(module_dir, raw_log_file, g_state.log_file, sizeof(g_state.log_file));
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
        long st;

        if (pop_rx_line(line, sizeof(line))) {
            st = STATUS_NOERROR;
        } else {
            st = serial_read_line(line, sizeof(line), timeout_ms == 0UL ? 0UL : remaining_timeout(start, timeout_ms));
        }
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

static unsigned long msg_can_id(const PASSTHRU_MSG *msg)
{
    if (msg == NULL || msg->DataSize < 4UL) {
        return 0UL;
    }
    return ((unsigned long)msg->Data[0] << 24) |
           ((unsigned long)msg->Data[1] << 16) |
           ((unsigned long)msg->Data[2] << 8) |
           (unsigned long)msg->Data[3];
}

static int filter_matches(const msg_filter_t *filter, const PASSTHRU_MSG *msg)
{
    unsigned long i;
    unsigned long size;

    if (filter == NULL || !filter->active || msg == NULL) {
        return 0;
    }

    size = filter->mask_size;
    if (filter->pattern_size < size) {
        size = filter->pattern_size;
    }
    if (msg->DataSize < size) {
        return 0;
    }
    for (i = 0UL; i < size; ++i) {
        if ((msg->Data[i] & filter->mask[i]) != (filter->pattern[i] & filter->mask[i])) {
            return 0;
        }
    }
    return 1;
}

static msg_filter_t *find_flow_filter_for_rx(const PASSTHRU_MSG *msg)
{
    unsigned int i;
    for (i = 0U; i < MAX_FILTERS; ++i) {
        if (g_state.filters[i].active &&
            g_state.filters[i].type == FLOW_CONTROL_FILTER &&
            filter_matches(&g_state.filters[i], msg)) {
            return &g_state.filters[i];
        }
    }
    return NULL;
}

static msg_filter_t *find_flow_filter_for_tx(const PASSTHRU_MSG *msg)
{
    unsigned int i;
    if (msg == NULL || msg->DataSize < 4UL) {
        return NULL;
    }
    for (i = 0U; i < MAX_FILTERS; ++i) {
        msg_filter_t *filter = &g_state.filters[i];
        if (filter->active && filter->type == FLOW_CONTROL_FILTER &&
            filter->flow_size >= 4UL && memcmp(filter->flow, msg->Data, 4U) == 0) {
            return filter;
        }
    }
    return NULL;
}

static int filters_allow_rx(const PASSTHRU_MSG *msg)
{
    unsigned int i;
    int has_accept_filter = 0;
    int accepted = 0;

    for (i = 0U; i < MAX_FILTERS; ++i) {
        msg_filter_t *filter = &g_state.filters[i];
        if (!filter->active) {
            continue;
        }
        if (filter->type == BLOCK_FILTER && filter_matches(filter, msg)) {
            return 0;
        }
        if (filter->type == PASS_FILTER || filter->type == FLOW_CONTROL_FILTER) {
            has_accept_filter = 1;
            if (filter_matches(filter, msg)) {
                accepted = 1;
            }
        }
    }
    return has_accept_filter ? accepted : 1;
}

static long send_slcan_frame_with_retry(const char *frame, uint64_t start, unsigned long timeout_ms, unsigned long index)
{
    DWORD left = timeout_ms == 0UL ? 0UL : remaining_timeout(start, timeout_ms);
    long st = slcan_send_command(frame, left);

    if (st != STATUS_NOERROR && timeout_ms != 0UL && slcan_command_was_rejected(frame)) {
        DWORD retry_left = remaining_timeout(start, timeout_ms);
        if (retry_left > SLCAN_REJECT_RETRY_DELAY_MS) {
            log_message(LOG_LEVEL_WARN, "PassThruWriteMsgs",
                        "adapter rejected frame[%lu]; retrying once after %lu ms",
                        index, SLCAN_REJECT_RETRY_DELAY_MS);
            Sleep(SLCAN_REJECT_RETRY_DELAY_MS);
            retry_left = remaining_timeout(start, timeout_ms);
            if (retry_left > 0UL) {
                st = slcan_send_command(frame, retry_left);
                if (st == STATUS_NOERROR) {
                    log_message(LOG_LEVEL_INFO, "PassThruWriteMsgs", "frame[%lu] succeeded on retry", index);
                }
            }
        }
    }
    return st;
}

static long send_raw_can_payload(
    const unsigned char id_bytes[4],
    unsigned long tx_flags,
    const unsigned char *payload,
    unsigned long payload_size,
    uint64_t start,
    unsigned long timeout_ms,
    unsigned long index)
{
    PASSTHRU_MSG raw;
    char frame[40];
    long st;

    if (id_bytes == NULL || payload == NULL || payload_size > 8UL) {
        return ERR_INVALID_MSG;
    }
    ZeroMemory(&raw, sizeof(raw));
    raw.ProtocolID = J2534_CAN;
    raw.TxFlags = tx_flags & CAN_29BIT_ID;
    raw.DataSize = 4UL + payload_size;
    memcpy(raw.Data, id_bytes, 4U);
    memcpy(raw.Data + 4U, payload, (size_t)payload_size);

    st = encode_slcan_tx(&raw, frame, sizeof(frame));
    if (st != STATUS_NOERROR) {
        return st;
    }
    log_message(LOG_LEVEL_DEBUG, "ISO15765", "wire frame[%lu]=%s", index, frame);
    return send_slcan_frame_with_retry(frame, start, timeout_ms, index);
}

static long send_iso15765_flow_control(const msg_filter_t *filter, uint64_t start, unsigned long timeout_ms)
{
    unsigned char payload[8] = {0x30U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
    unsigned long payload_size = 3UL;

    if (filter == NULL || filter->flow_size < 4UL) {
        set_last_error("No ISO15765 flow-control filter for multi-frame response");
        return ERR_FAILED;
    }
    payload[1] = (unsigned char)(g_state.iso15765_bs & 0xFFUL);
    payload[2] = (unsigned char)(g_state.iso15765_stmin & 0xFFUL);
    if ((filter->flow_tx_flags & ISO15765_FRAME_PAD) != 0UL) {
        payload_size = 8UL;
    }
    log_message(LOG_LEVEL_DEBUG, "ISO15765", "sending flow control BS=%u STmin=%u",
                (unsigned int)payload[1], (unsigned int)payload[2]);
    return send_raw_can_payload(filter->flow, filter->flow_tx_flags, payload, payload_size, start, timeout_ms, 0UL);
}

static long read_one_iso15765_message(PASSTHRU_MSG *msg, DWORD timeout_ms)
{
    uint64_t start = now_ms();

    for (;;) {
        PASSTHRU_MSG raw;
        unsigned long dlc;
        unsigned char frame_type;
        long st = read_one_can_frame(&raw, timeout_ms == 0UL ? 0UL : remaining_timeout(start, timeout_ms), J2534_CAN);

        if (st != STATUS_NOERROR) {
            return st;
        }
        if (raw.DataSize <= 4UL || !filters_allow_rx(&raw)) {
            if (timeout_ms == 0UL) {
                return ERR_TIMEOUT;
            }
            continue;
        }

        dlc = raw.DataSize - 4UL;
        frame_type = (unsigned char)(raw.Data[4] >> 4);
        if (frame_type == 0U) {
            unsigned long payload_size = (unsigned long)(raw.Data[4] & 0x0FU);
            if (payload_size > dlc - 1UL || payload_size + 4UL > sizeof(msg->Data)) {
                continue;
            }
            ZeroMemory(msg, sizeof(*msg));
            msg->ProtocolID = J2534_ISO15765;
            msg->RxStatus = raw.RxStatus;
            msg->Timestamp = raw.Timestamp;
            msg->DataSize = 4UL + payload_size;
            memcpy(msg->Data, raw.Data, 4U);
            memcpy(msg->Data + 4U, raw.Data + 5U, (size_t)payload_size);
            return STATUS_NOERROR;
        }

        if (frame_type == 1U && dlc >= 2UL) {
            unsigned long total_size = ((unsigned long)(raw.Data[4] & 0x0FU) << 8) | (unsigned long)raw.Data[5];
            unsigned long copied;
            unsigned int expected_sequence = 1U;
            unsigned long frames_in_block = 0UL;
            msg_filter_t *flow_filter;

            if (total_size == 0UL || total_size + 4UL > sizeof(msg->Data)) {
                set_last_error("ISO15765 response is too large");
                return ERR_INVALID_MSG;
            }
            ZeroMemory(msg, sizeof(*msg));
            msg->ProtocolID = J2534_ISO15765;
            msg->RxStatus = raw.RxStatus;
            msg->Timestamp = raw.Timestamp;
            msg->DataSize = 4UL + total_size;
            memcpy(msg->Data, raw.Data, 4U);
            copied = dlc - 2UL;
            if (copied > total_size) {
                copied = total_size;
            }
            memcpy(msg->Data + 4U, raw.Data + 6U, (size_t)copied);

            flow_filter = find_flow_filter_for_rx(&raw);
            st = send_iso15765_flow_control(flow_filter, start, timeout_ms);
            if (st != STATUS_NOERROR) {
                return st;
            }

            while (copied < total_size) {
                PASSTHRU_MSG cf;
                unsigned long cf_dlc;
                unsigned long chunk;
                st = read_one_can_frame(&cf, timeout_ms == 0UL ? 0UL : remaining_timeout(start, timeout_ms), J2534_CAN);
                if (st != STATUS_NOERROR) {
                    return st;
                }
                cf_dlc = cf.DataSize >= 4UL ? cf.DataSize - 4UL : 0UL;
                if (cf_dlc < 2UL || msg_can_id(&cf) != msg_can_id(&raw) ||
                    (cf.Data[4] >> 4) != 2U || (cf.Data[4] & 0x0FU) != expected_sequence) {
                    continue;
                }
                chunk = cf_dlc - 1UL;
                if (chunk > total_size - copied) {
                    chunk = total_size - copied;
                }
                memcpy(msg->Data + 4UL + copied, cf.Data + 5U, (size_t)chunk);
                copied += chunk;
                expected_sequence = (expected_sequence + 1U) & 0x0FU;
                frames_in_block++;

                if (g_state.iso15765_bs != 0UL && frames_in_block >= g_state.iso15765_bs && copied < total_size) {
                    st = send_iso15765_flow_control(flow_filter, start, timeout_ms);
                    if (st != STATUS_NOERROR) {
                        return st;
                    }
                    frames_in_block = 0UL;
                }
            }
            return STATUS_NOERROR;
        }

        if (timeout_ms == 0UL) {
            return ERR_TIMEOUT;
        }
    }
}

static long wait_for_iso15765_flow_control(
    const msg_filter_t *filter,
    unsigned char *block_size,
    unsigned char *stmin,
    uint64_t start,
    unsigned long timeout_ms)
{
    for (;;) {
        PASSTHRU_MSG raw;
        long st = read_one_can_frame(&raw, timeout_ms == 0UL ? 0UL : remaining_timeout(start, timeout_ms), J2534_CAN);
        if (st != STATUS_NOERROR) {
            return st;
        }
        if (raw.DataSize < 7UL || (raw.Data[4] >> 4) != 3U) {
            continue;
        }
        if (filter != NULL && !filter_matches(filter, &raw)) {
            continue;
        }
        if ((raw.Data[4] & 0x0FU) == 1U) {
            continue;
        }
        if ((raw.Data[4] & 0x0FU) != 0U) {
            set_last_error("ISO15765 peer rejected multi-frame request");
            return ERR_FAILED;
        }
        *block_size = raw.Data[5];
        *stmin = raw.Data[6];
        return STATUS_NOERROR;
    }
}

static void sleep_iso15765_stmin(unsigned char stmin)
{
    if (stmin <= 0x7FU && stmin > 0U) {
        Sleep((DWORD)stmin);
    } else if (stmin >= 0xF1U && stmin <= 0xF9U) {
        Sleep(1UL);
    }
}

static long send_one_iso15765_message(const PASSTHRU_MSG *msg, uint64_t start, unsigned long timeout_ms, unsigned long index)
{
    unsigned long payload_size;
    unsigned char frame[8] = {0U};
    unsigned long frame_size;
    long st;

    if (msg == NULL || msg->DataSize < 4UL) {
        return ERR_INVALID_MSG;
    }
    payload_size = msg->DataSize - 4UL;
    if (payload_size == 0UL || payload_size > 4095UL) {
        set_last_error("ISO15765 payload size must be 1..4095 bytes");
        return ERR_INVALID_MSG;
    }

    if (payload_size <= 7UL) {
        frame[0] = (unsigned char)payload_size;
        memcpy(frame + 1U, msg->Data + 4U, (size_t)payload_size);
        frame_size = payload_size + 1UL;
        if ((msg->TxFlags & ISO15765_FRAME_PAD) != 0UL) {
            frame_size = 8UL;
        }
        return send_raw_can_payload(msg->Data, msg->TxFlags, frame, frame_size, start, timeout_ms, index);
    }

    frame[0] = (unsigned char)(0x10U | ((payload_size >> 8) & 0x0FU));
    frame[1] = (unsigned char)(payload_size & 0xFFUL);
    memcpy(frame + 2U, msg->Data + 4U, 6U);
    st = send_raw_can_payload(msg->Data, msg->TxFlags, frame, 8UL, start, timeout_ms, index);
    if (st == STATUS_NOERROR) {
        msg_filter_t *filter = find_flow_filter_for_tx(msg);
        unsigned char block_size = 0U;
        unsigned char stmin = 0U;
        unsigned long offset = 6UL;
        unsigned int sequence = 1U;
        unsigned int sent_in_block = 0U;

        st = wait_for_iso15765_flow_control(filter, &block_size, &stmin, start, timeout_ms);
        while (st == STATUS_NOERROR && offset < payload_size) {
            unsigned long chunk = payload_size - offset;
            if (chunk > 7UL) {
                chunk = 7UL;
            }
            ZeroMemory(frame, sizeof(frame));
            frame[0] = (unsigned char)(0x20U | (sequence & 0x0FU));
            memcpy(frame + 1U, msg->Data + 4UL + offset, (size_t)chunk);
            frame_size = chunk + 1UL;
            if ((msg->TxFlags & ISO15765_FRAME_PAD) != 0UL) {
                frame_size = 8UL;
            }
            sleep_iso15765_stmin(stmin);
            st = send_raw_can_payload(msg->Data, msg->TxFlags, frame, frame_size, start, timeout_ms, index);
            if (st != STATUS_NOERROR) {
                break;
            }
            offset += chunk;
            sequence = (sequence + 1U) & 0x0FU;
            sent_in_block++;
            if (block_size != 0U && sent_in_block >= block_size && offset < payload_size) {
                st = wait_for_iso15765_flow_control(filter, &block_size, &stmin, start, timeout_ms);
                sent_in_block = 0U;
            }
        }
    }
    return st;
}

static DWORD WINAPI periodic_worker_proc(LPVOID parameter)
{
    (void)parameter;
    for (;;) {
        DWORD wait_ms = INFINITE;
        DWORD wait_result;
        uint64_t current;
        unsigned int i;

        EnterCriticalSection(&g_state.lock);
        if (g_state.periodic_shutdown) {
            LeaveCriticalSection(&g_state.lock);
            break;
        }
        current = now_ms();
        for (i = 0U; i < MAX_PERIODIC_MSGS; ++i) {
            periodic_msg_t *entry = &g_state.periodic_msgs[i];
            if (entry->active) {
                uint64_t until_due = entry->next_due_ms > current ? entry->next_due_ms - current : 0U;
                if (until_due < (uint64_t)wait_ms) {
                    wait_ms = (DWORD)until_due;
                }
            }
        }
        LeaveCriticalSection(&g_state.lock);

        wait_result = WaitForSingleObject(g_state.periodic_wake_event, wait_ms);
        if (wait_result == WAIT_OBJECT_0) {
            continue;
        }

        EnterCriticalSection(&g_state.lock);
        if (g_state.periodic_shutdown || !g_state.device_open || g_state.channel_id == 0UL) {
            LeaveCriticalSection(&g_state.lock);
            break;
        }
        current = now_ms();
        for (i = 0U; i < MAX_PERIODIC_MSGS; ++i) {
            periodic_msg_t *entry = &g_state.periodic_msgs[i];
            if (!entry->active || entry->next_due_ms > current) {
                continue;
            }
            if (g_state.protocol_id == J2534_ISO15765) {
                (void)send_one_iso15765_message(&entry->msg, now_ms(), 1000UL, entry->id);
            } else {
                char frame[40];
                if (encode_slcan_tx(&entry->msg, frame, sizeof(frame)) == STATUS_NOERROR) {
                    (void)send_slcan_frame_with_retry(frame, now_ms(), 1000UL, entry->id);
                }
            }
            entry->next_due_ms = now_ms() + (uint64_t)entry->interval_ms;
        }
        LeaveCriticalSection(&g_state.lock);
    }
    return 0UL;
}

static void stop_periodic_worker(void)
{
    HANDLE thread = NULL;
    HANDLE wake_event = NULL;

    if (!g_state.lock_ready) {
        return;
    }
    EnterCriticalSection(&g_state.lock);
    if (g_state.periodic_thread != NULL) {
        g_state.periodic_shutdown = 1;
        ZeroMemory(g_state.periodic_msgs, sizeof(g_state.periodic_msgs));
        thread = g_state.periodic_thread;
        wake_event = g_state.periodic_wake_event;
        if (wake_event != NULL) {
            SetEvent(wake_event);
        }
        g_state.periodic_thread = NULL;
        g_state.periodic_wake_event = NULL;
    }
    LeaveCriticalSection(&g_state.lock);

    if (thread != NULL) {
        (void)WaitForSingleObject(thread, 2000UL);
        CloseHandle(thread);
    }
    if (wake_event != NULL) {
        CloseHandle(wake_event);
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
    long rc;
    (void)pName;

    log_message(LOG_LEVEL_INFO, "PassThruOpen", "called (pName=%p, pDeviceID=%p)", pName, (void*)pDeviceID);

    if (pDeviceID == NULL) {
        rc = ERR_NULL_PARAMETER;
        set_last_error("pDeviceID is NULL");
        log_result("PassThruOpen", rc, "pDeviceID is NULL");
        return rc;
    }

    EnterCriticalSection(&g_state.lock);

    if (g_state.device_open) {
        rc = ERR_DEVICE_IN_USE;
        set_last_error("Device already open");
        log_result("PassThruOpen", rc, "already open");
        LeaveCriticalSection(&g_state.lock);
        return rc;
    }

    load_config();
    st = serial_open();
    if (st != STATUS_NOERROR) {
        rc = st;
        log_result("PassThruOpen", rc, "serial_open failed");
        LeaveCriticalSection(&g_state.lock);
        return rc;
    }

    g_state.device_open = 1;
    g_state.channel_id = 0;
    g_state.protocol_id = 0;
    g_state.next_filter_id = 1;
    ZeroMemory(g_state.filters, sizeof(g_state.filters));
    g_state.iso15765_bs = 0UL;
    g_state.iso15765_stmin = 0UL;
    clear_rx_line_queue();
    ZeroMemory(g_state.periodic_msgs, sizeof(g_state.periodic_msgs));
    g_state.periodic_shutdown = 0;
    g_state.next_periodic_id = 1UL;
    *pDeviceID = 1UL;

    set_last_error("No error");
    rc = STATUS_NOERROR;
    LeaveCriticalSection(&g_state.lock);
    log_result("PassThruOpen", rc, "device opened");
    return rc;
}

J2534_API PassThruClose(unsigned long DeviceID)
{
    long rc;

    log_message(LOG_LEVEL_INFO, "PassThruClose", "called (DeviceID=%lu)", DeviceID);

    if (DeviceID == 1UL) {
        stop_periodic_worker();
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_device_valid(DeviceID)) {
        rc = ERR_DEVICE_NOT_CONNECTED;
        set_last_error("Invalid device ID");
        LeaveCriticalSection(&g_state.lock);
        log_result("PassThruClose", rc, "invalid device id");
        return rc;
    }

    if (g_state.channel_id != 0UL) {
        (void)slcan_send_command("C", 300);
    }

    serial_close();
    g_state.device_open = 0;
    g_state.channel_id = 0;
    g_state.protocol_id = 0;

    set_last_error("No error");
    rc = STATUS_NOERROR;
    LeaveCriticalSection(&g_state.lock);
    log_result("PassThruClose", rc, "device closed");
    return rc;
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

    log_message(LOG_LEVEL_INFO, "PassThruConnect", "called (DeviceID=%lu, ProtocolID=%lu, Flags=%lu, BaudRate=%lu, pChannelID=%p)",
                DeviceID, ProtocolID, Flags, BaudRate, (void*)pChannelID);

    if (pChannelID == NULL) {
        set_last_error("pChannelID is NULL");
        log_result("PassThruConnect", ERR_NULL_PARAMETER, "pChannelID is NULL");
        return ERR_NULL_PARAMETER;
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_device_valid(DeviceID)) {
        set_last_error("Device not open");
        LeaveCriticalSection(&g_state.lock);
        log_result("PassThruConnect", ERR_DEVICE_NOT_CONNECTED, "invalid device id");
        return ERR_DEVICE_NOT_CONNECTED;
    }

    if (g_state.channel_id != 0UL) {
        set_last_error("Only one channel is supported");
        LeaveCriticalSection(&g_state.lock);
        log_result("PassThruConnect", ERR_EXCEEDED_LIMIT, "channel already open");
        return ERR_EXCEEDED_LIMIT;
    }

    if (ProtocolID != J2534_CAN && ProtocolID != J2534_ISO15765) {
        set_last_error("Only CAN/ISO15765 protocol IDs are supported");
        LeaveCriticalSection(&g_state.lock);
        log_result("PassThruConnect", ERR_INVALID_PROTOCOL_ID, "invalid protocol");
        return ERR_INVALID_PROTOCOL_ID;
    }

    use_baud = (BaudRate == 0UL) ? g_state.can_baud : BaudRate;
    if (!slcan_baud_cmd(use_baud, baud_cmd)) {
        set_last_error("Unsupported CAN bitrate for SLCAN (use one of 10k..1M standard rates)");
        LeaveCriticalSection(&g_state.lock);
        log_result("PassThruConnect", ERR_NOT_SUPPORTED, "unsupported CAN bitrate");
        return ERR_NOT_SUPPORTED;
    }

    (void)slcan_send_command("C", 300);
    st = slcan_send_command(baud_cmd, 800);
    if (st != STATUS_NOERROR) {
        log_result("PassThruConnect", st, "failed to set baud");
        LeaveCriticalSection(&g_state.lock);
        return st;
    }

    st = slcan_send_command("O", 800);
    if (st != STATUS_NOERROR) {
        log_result("PassThruConnect", st, "failed to open CAN channel");
        LeaveCriticalSection(&g_state.lock);
        return st;
    }

    g_state.channel_id = 1UL;
    g_state.protocol_id = ProtocolID;
    g_state.can_baud = use_baud;
    ZeroMemory(g_state.filters, sizeof(g_state.filters));
    g_state.next_filter_id = 1UL;
    clear_rx_line_queue();
    *pChannelID = 1UL;
    if (g_state.log_level >= LOG_LEVEL_DEBUG) {
        log_message(LOG_LEVEL_DEBUG, "PassThruConnect", "pChannelID set to %lu", *pChannelID);
    }

    set_last_error("No error");
    log_result("PassThruConnect", STATUS_NOERROR, "channel opened");
    LeaveCriticalSection(&g_state.lock);
    return STATUS_NOERROR;
}

J2534_API PassThruDisconnect(unsigned long ChannelID)
{
    long rc;

    log_message(LOG_LEVEL_INFO, "PassThruDisconnect", "called (ChannelID=%lu)", ChannelID);

    if (ChannelID == 1UL) {
        stop_periodic_worker();
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        rc = ERR_INVALID_CHANNEL_ID;
        set_last_error("Invalid channel ID");
        LeaveCriticalSection(&g_state.lock);
        log_result("PassThruDisconnect", rc, "invalid channel id");
        return rc;
    }

    (void)slcan_send_command("C", 500);
    g_state.channel_id = 0UL;
    g_state.protocol_id = 0UL;
    ZeroMemory(g_state.filters, sizeof(g_state.filters));
    clear_rx_line_queue();

    rc = STATUS_NOERROR;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    log_result("PassThruDisconnect", rc, "channel closed");
    return rc;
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
    long rc;

    log_message(LOG_LEVEL_INFO, "PassThruReadMsgs", "called (ChannelID=%lu, pMsg=%p, pNumMsgs=%p, Timeout=%lu)",
                ChannelID, (void*)pMsg, (void*)pNumMsgs, Timeout);

    if (pMsg == NULL || pNumMsgs == NULL) {
        rc = ERR_NULL_PARAMETER;
        set_last_error("pMsg or pNumMsgs is NULL");
        log_result("PassThruReadMsgs", rc, "pMsg or pNumMsgs is NULL");
        return rc;
    }
    want = *pNumMsgs;
    if (g_state.log_level >= LOG_LEVEL_DEBUG) {
        log_message(LOG_LEVEL_DEBUG, "PassThruReadMsgs", "requested=%lu", want);
    }
    if (want == 0UL) {
        rc = ERR_INVALID_MSG;
        set_last_error("Requested message count is zero");
        log_result("PassThruReadMsgs", rc, "requested zero messages");
        return rc;
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        rc = ERR_INVALID_CHANNEL_ID;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        log_result("PassThruReadMsgs", rc, "invalid channel id");
        return rc;
    }

    start = now_ms();
    while (got < want) {
        DWORD left = Timeout == 0UL ? 0UL : remaining_timeout(start, Timeout);
        if (g_state.protocol_id == J2534_ISO15765) {
            st = read_one_iso15765_message(&pMsg[got], left);
        } else {
            st = read_one_can_frame(&pMsg[got], left, J2534_CAN);
        }
        if (st == ERR_TIMEOUT) {
            if (got > 0UL) {
                *pNumMsgs = got;
                rc = STATUS_NOERROR;
                log_message(LOG_LEVEL_DEBUG, "PassThruReadMsgs", "received=%lu", got);
                log_result("PassThruReadMsgs", rc, "partial read finished");
                LeaveCriticalSection(&g_state.lock);
                return rc;
            }
            *pNumMsgs = 0UL;
            rc = ERR_TIMEOUT;
            log_message(LOG_LEVEL_DEBUG, "PassThruReadMsgs", "received=%lu", got);
            log_result("PassThruReadMsgs", rc, "timeout before any frame");
            LeaveCriticalSection(&g_state.lock);
            return rc;
        }
        if (st != STATUS_NOERROR) {
            *pNumMsgs = got;
            rc = st;
            log_message(LOG_LEVEL_DEBUG, "PassThruReadMsgs", "receive failed after=%lu", got);
            log_result("PassThruReadMsgs", rc, "serial read/parsing failed");
            LeaveCriticalSection(&g_state.lock);
            return rc;
        }
        log_passthru_msg("PassThruReadMsgs", "rx", got, &pMsg[got]);
        got++;
        if (Timeout == 0UL) {
            break;
        }
    }

    *pNumMsgs = got;
    rc = STATUS_NOERROR;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    log_message(LOG_LEVEL_DEBUG, "PassThruReadMsgs", "received=%lu", got);
    log_result("PassThruReadMsgs", rc, "read complete");
    return rc;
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
    long rc;

    log_message(LOG_LEVEL_INFO, "PassThruWriteMsgs", "called (ChannelID=%lu, pMsg=%p, pNumMsgs=%p, Timeout=%lu)",
                ChannelID, (void*)pMsg, (void*)pNumMsgs, Timeout);

    if (pMsg == NULL || pNumMsgs == NULL) {
        rc = ERR_NULL_PARAMETER;
        set_last_error("pMsg or pNumMsgs is NULL");
        log_result("PassThruWriteMsgs", rc, "pMsg or pNumMsgs is NULL");
        return rc;
    }
    want = *pNumMsgs;
    if (g_state.log_level >= LOG_LEVEL_DEBUG) {
        log_message(LOG_LEVEL_DEBUG, "PassThruWriteMsgs", "requested=%lu", want);
    }
    if (want == 0UL) {
        rc = ERR_INVALID_MSG;
        set_last_error("Requested message count is zero");
        log_result("PassThruWriteMsgs", rc, "requested zero messages");
        return rc;
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        rc = ERR_INVALID_CHANNEL_ID;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        log_result("PassThruWriteMsgs", rc, "invalid channel id");
        return rc;
    }

    start = now_ms();
    while (sent < want) {
        log_passthru_msg("PassThruWriteMsgs", "tx", sent, &pMsg[sent]);

        if (g_state.protocol_id == J2534_ISO15765) {
            st = send_one_iso15765_message(&pMsg[sent], start, Timeout, sent);
        } else {
            char frame[40];
            st = encode_slcan_tx(&pMsg[sent], frame, sizeof(frame));
            if (st == STATUS_NOERROR) {
                log_message(LOG_LEVEL_DEBUG, "PassThruWriteMsgs", "frame[%lu]=%s", sent, frame);
                st = send_slcan_frame_with_retry(frame, start, Timeout, sent);
            }
        }
        if (st != STATUS_NOERROR) {
            *pNumMsgs = sent;
            rc = st;
            log_message(LOG_LEVEL_DEBUG, "PassThruWriteMsgs", "frame send failed at index=%lu", sent);
            log_result("PassThruWriteMsgs", rc, "serial send failed");
            LeaveCriticalSection(&g_state.lock);
            return rc;
        }

        sent++;
        if (Timeout == 0UL) {
            break;
        }
    }

    *pNumMsgs = sent;
    rc = STATUS_NOERROR;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    log_message(LOG_LEVEL_DEBUG, "PassThruWriteMsgs", "sent=%lu", sent);
    log_result("PassThruWriteMsgs", rc, "write complete");
    return rc;
}

J2534_API PassThruStartPeriodicMsg(
    unsigned long ChannelID,
    PASSTHRU_MSG *pMsg,
    unsigned long *pMsgID,
    unsigned long TimeInterval)
{
    long rc;
    unsigned int slot;
    periodic_msg_t *entry = NULL;

    log_message(LOG_LEVEL_INFO, "PassThruStartPeriodicMsg", "called (ChannelID=%lu, pMsg=%p, pMsgID=%p, TimeInterval=%lu)",
                ChannelID, (void*)pMsg, (void*)pMsgID, TimeInterval);
    if (g_state.log_level >= LOG_LEVEL_DEBUG) {
        log_message(LOG_LEVEL_DEBUG, "PassThruStartPeriodicMsg", "TimeInterval=%lu", TimeInterval);
    }

    log_passthru_msg("PassThruStartPeriodicMsg", "periodic", 0UL, pMsg);
    if (pMsg == NULL || pMsgID == NULL) {
        set_last_error("pMsg or pMsgID is NULL");
        log_result("PassThruStartPeriodicMsg", ERR_NULL_PARAMETER, "invalid arguments");
        return ERR_NULL_PARAMETER;
    }
    if (TimeInterval == 0UL) {
        set_last_error("Periodic message interval must be nonzero");
        log_result("PassThruStartPeriodicMsg", ERR_INVALID_MSG, "invalid interval");
        return ERR_INVALID_MSG;
    }

    EnterCriticalSection(&g_state.lock);
    if (!is_channel_valid(ChannelID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        log_result("PassThruStartPeriodicMsg", ERR_INVALID_CHANNEL_ID, "invalid channel id");
        return ERR_INVALID_CHANNEL_ID;
    }
    for (slot = 0U; slot < MAX_PERIODIC_MSGS; ++slot) {
        if (!g_state.periodic_msgs[slot].active) {
            entry = &g_state.periodic_msgs[slot];
            break;
        }
    }
    if (entry == NULL) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Periodic message limit reached");
        log_result("PassThruStartPeriodicMsg", ERR_EXCEEDED_LIMIT, "periodic limit reached");
        return ERR_EXCEEDED_LIMIT;
    }

    if (g_state.periodic_thread == NULL) {
        g_state.periodic_shutdown = 0;
        g_state.periodic_wake_event = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (g_state.periodic_wake_event == NULL) {
            LeaveCriticalSection(&g_state.lock);
            set_last_error("Failed to create periodic-message event");
            log_result("PassThruStartPeriodicMsg", ERR_FAILED, "CreateEvent failed");
            return ERR_FAILED;
        }
        g_state.periodic_thread = CreateThread(NULL, 0U, periodic_worker_proc, NULL, 0U, NULL);
        if (g_state.periodic_thread == NULL) {
            CloseHandle(g_state.periodic_wake_event);
            g_state.periodic_wake_event = NULL;
            LeaveCriticalSection(&g_state.lock);
            set_last_error("Failed to create periodic-message thread");
            log_result("PassThruStartPeriodicMsg", ERR_FAILED, "CreateThread failed");
            return ERR_FAILED;
        }
    }

    ZeroMemory(entry, sizeof(*entry));
    entry->active = 1;
    entry->id = g_state.next_periodic_id++;
    entry->interval_ms = TimeInterval;
    entry->next_due_ms = now_ms() + (uint64_t)TimeInterval;
    memcpy(&entry->msg, pMsg, sizeof(entry->msg));
    *pMsgID = entry->id;
    SetEvent(g_state.periodic_wake_event);
    rc = STATUS_NOERROR;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    log_result("PassThruStartPeriodicMsg", rc, "periodic message started");
    return rc;
}

J2534_API PassThruStopPeriodicMsg(unsigned long ChannelID, unsigned long MsgID)
{
    long rc;
    unsigned int i;
    int found = 0;

    log_message(LOG_LEVEL_INFO, "PassThruStopPeriodicMsg", "called (ChannelID=%lu, MsgID=%lu)", ChannelID, MsgID);

    EnterCriticalSection(&g_state.lock);
    if (!is_channel_valid(ChannelID)) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        log_result("PassThruStopPeriodicMsg", ERR_INVALID_CHANNEL_ID, "invalid channel id");
        return ERR_INVALID_CHANNEL_ID;
    }
    for (i = 0U; i < MAX_PERIODIC_MSGS; ++i) {
        if (g_state.periodic_msgs[i].active && g_state.periodic_msgs[i].id == MsgID) {
            ZeroMemory(&g_state.periodic_msgs[i], sizeof(g_state.periodic_msgs[i]));
            found = 1;
            break;
        }
    }
    if (!found) {
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid periodic message ID");
        log_result("PassThruStopPeriodicMsg", ERR_INVALID_MSG, "invalid message id");
        return ERR_INVALID_MSG;
    }
    if (g_state.periodic_wake_event != NULL) {
        SetEvent(g_state.periodic_wake_event);
    }
    rc = STATUS_NOERROR;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    log_result("PassThruStopPeriodicMsg", rc, "periodic message stopped");
    return rc;
}

J2534_API PassThruStartMsgFilter(
    unsigned long ChannelID,
    unsigned long FilterType,
    PASSTHRU_MSG *pMaskMsg,
    PASSTHRU_MSG *pPatternMsg,
    PASSTHRU_MSG *pFlowControlMsg,
    unsigned long *pFilterID)
{
    long rc;

    log_message(LOG_LEVEL_INFO, "PassThruStartMsgFilter", "called (ChannelID=%lu, FilterType=%lu, pMaskMsg=%p, pPatternMsg=%p, pFlowControlMsg=%p, pFilterID=%p)",
                ChannelID, FilterType, (void*)pMaskMsg, (void*)pPatternMsg, (void*)pFlowControlMsg, (void*)pFilterID);
    log_message(LOG_LEVEL_DEBUG, "PassThruStartMsgFilter", "FilterType=%lu", FilterType);
    log_passthru_msg("PassThruStartMsgFilter", "mask", 0UL, pMaskMsg);
    log_passthru_msg("PassThruStartMsgFilter", "pattern", 0UL, pPatternMsg);
    log_passthru_msg("PassThruStartMsgFilter", "flow", 0UL, pFlowControlMsg);

    if (pFilterID == NULL || pMaskMsg == NULL || pPatternMsg == NULL) {
        rc = ERR_NULL_PARAMETER;
        set_last_error("pFilterID, pMaskMsg or pPatternMsg is NULL");
        log_result("PassThruStartMsgFilter", rc, "invalid arguments");
        return rc;
    }

    EnterCriticalSection(&g_state.lock);

    if (!is_channel_valid(ChannelID)) {
        rc = ERR_INVALID_CHANNEL_ID;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        log_result("PassThruStartMsgFilter", rc, "invalid channel id");
        return rc;
    }

    if (FilterType != PASS_FILTER && FilterType != BLOCK_FILTER && FilterType != FLOW_CONTROL_FILTER) {
        rc = ERR_NOT_SUPPORTED;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Unsupported filter type");
        log_result("PassThruStartMsgFilter", rc, "unsupported filter type");
        return rc;
    }

    if (FilterType == FLOW_CONTROL_FILTER && pFlowControlMsg == NULL) {
        rc = ERR_NULL_PARAMETER;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("FLOW_CONTROL_FILTER requires pFlowControlMsg");
        log_result("PassThruStartMsgFilter", rc, "missing flow-control message");
        return rc;
    }
    if (pMaskMsg->DataSize > FILTER_DATA_MAX || pPatternMsg->DataSize > FILTER_DATA_MAX ||
        (pFlowControlMsg != NULL && pFlowControlMsg->DataSize > FILTER_DATA_MAX)) {
        rc = ERR_INVALID_MSG;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Filter header is too large");
        log_result("PassThruStartMsgFilter", rc, "filter header too large");
        return rc;
    }

    {
        unsigned int slot;
        msg_filter_t *filter = NULL;
        for (slot = 0U; slot < MAX_FILTERS; ++slot) {
            if (!g_state.filters[slot].active) {
                filter = &g_state.filters[slot];
                break;
            }
        }
        if (filter == NULL) {
            rc = ERR_EXCEEDED_LIMIT;
            LeaveCriticalSection(&g_state.lock);
            set_last_error("Message filter limit reached");
            log_result("PassThruStartMsgFilter", rc, "filter limit reached");
            return rc;
        }

        ZeroMemory(filter, sizeof(*filter));
        filter->active = 1;
        filter->id = g_state.next_filter_id++;
        filter->type = FilterType;
        filter->mask_size = pMaskMsg->DataSize;
        filter->pattern_size = pPatternMsg->DataSize;
        memcpy(filter->mask, pMaskMsg->Data, (size_t)filter->mask_size);
        memcpy(filter->pattern, pPatternMsg->Data, (size_t)filter->pattern_size);
        if (pFlowControlMsg != NULL) {
            filter->flow_size = pFlowControlMsg->DataSize;
            filter->flow_tx_flags = pFlowControlMsg->TxFlags;
            memcpy(filter->flow, pFlowControlMsg->Data, (size_t)filter->flow_size);
        }
        *pFilterID = filter->id;
    }

    rc = STATUS_NOERROR;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    if (g_state.log_level >= LOG_LEVEL_DEBUG) {
        log_message(LOG_LEVEL_DEBUG, "PassThruStartMsgFilter", "assigned FilterID=%lu", *pFilterID);
    }
    log_result("PassThruStartMsgFilter", rc, "filter created");
    return rc;
}

J2534_API PassThruStopMsgFilter(unsigned long ChannelID, unsigned long FilterID)
{
    long rc;

    log_message(LOG_LEVEL_INFO, "PassThruStopMsgFilter", "called (ChannelID=%lu, FilterID=%lu)", ChannelID, FilterID);

    EnterCriticalSection(&g_state.lock);
    if (!is_channel_valid(ChannelID)) {
        rc = ERR_INVALID_CHANNEL_ID;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        log_result("PassThruStopMsgFilter", rc, "invalid channel id");
        return rc;
    }
    {
        unsigned int i;
        int found = 0;
        for (i = 0U; i < MAX_FILTERS; ++i) {
            if (g_state.filters[i].active && g_state.filters[i].id == FilterID) {
                ZeroMemory(&g_state.filters[i], sizeof(g_state.filters[i]));
                found = 1;
                break;
            }
        }
        if (!found) {
            rc = ERR_INVALID_MSG;
            set_last_error("Invalid filter ID");
            LeaveCriticalSection(&g_state.lock);
            log_result("PassThruStopMsgFilter", rc, "invalid filter id");
            return rc;
        }
    }
    rc = STATUS_NOERROR;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    log_result("PassThruStopMsgFilter", rc, "filter stopped");
    return rc;
}

J2534_API PassThruSetProgrammingVoltage(unsigned long DeviceID, unsigned long PinNumber, unsigned long Voltage)
{
    long rc = ERR_NOT_SUPPORTED;

    log_message(LOG_LEVEL_INFO, "PassThruSetProgrammingVoltage", "called (DeviceID=%lu, PinNumber=%lu, Voltage=%lu)", DeviceID, PinNumber, Voltage);

    (void)DeviceID;
    (void)PinNumber;
    (void)Voltage;
    set_last_error("Programming voltage control is not supported");
    log_result("PassThruSetProgrammingVoltage", rc, "unsupported");
    return rc;
}

J2534_API PassThruReadVersion(
    unsigned long DeviceID,
    char *pFirmwareVersion,
    char *pDllVersion,
    char *pApiVersion)
{
    long rc;

    log_message(LOG_LEVEL_INFO, "PassThruReadVersion", "called (DeviceID=%lu, pFirmwareVersion=%p, pDllVersion=%p, pApiVersion=%p)",
                DeviceID, (void*)pFirmwareVersion, (void*)pDllVersion, (void*)pApiVersion);

    if (pFirmwareVersion == NULL || pDllVersion == NULL || pApiVersion == NULL) {
        rc = ERR_NULL_PARAMETER;
        set_last_error("Version pointer is NULL");
        log_result("PassThruReadVersion", rc, "version pointer is NULL");
        return rc;
    }

    EnterCriticalSection(&g_state.lock);
    if (!is_device_valid(DeviceID)) {
        rc = ERR_DEVICE_NOT_CONNECTED;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Device not open");
        log_result("PassThruReadVersion", rc, "invalid device id");
        return rc;
    }

    lstrcpynA(pFirmwareVersion, "SLCAN", 80);
    lstrcpynA(pDllVersion, "1.0.0", 80);
    lstrcpynA(pApiVersion, "04.04", 80);
    if (g_state.log_level >= LOG_LEVEL_DEBUG) {
        log_message(LOG_LEVEL_DEBUG, "PassThruReadVersion", "Firmware=%s, Dll=%s, Api=%s",
                    pFirmwareVersion, pDllVersion, pApiVersion);
    }

    rc = STATUS_NOERROR;
    set_last_error("No error");
    LeaveCriticalSection(&g_state.lock);
    log_result("PassThruReadVersion", rc, "version read");
    return rc;
}

J2534_API PassThruGetLastError(char *pErrorDescription)
{
    long rc;

    log_message(LOG_LEVEL_DEBUG, "PassThruGetLastError", "called (pErrorDescription=%p)", (void*)pErrorDescription);

    if (pErrorDescription == NULL) {
        rc = ERR_NULL_PARAMETER;
        set_last_error("pErrorDescription is NULL");
        log_result("PassThruGetLastError", rc, "pErrorDescription is NULL");
        return rc;
    }
    lstrcpynA(pErrorDescription, g_state.last_error, 80);
    rc = STATUS_NOERROR;
    log_result("PassThruGetLastError", rc, g_state.last_error);
    return rc;
}

J2534_API PassThruIoctl(
    unsigned long ChannelID,
    unsigned long IoctlID,
    void *pInput,
    void *pOutput)
{
    long rc = ERR_INVALID_IOCTL_ID;

    log_message(LOG_LEVEL_INFO, "PassThruIoctl", "called (ChannelID=%lu, IoctlID=%lu, pInput=%p, pOutput=%p)",
                ChannelID, IoctlID, pInput, pOutput);
    if (g_state.log_level >= LOG_LEVEL_DEBUG) {
        log_message(LOG_LEVEL_DEBUG, "PassThruIoctl", "ChannelID=%lu IoctlID=%lu", ChannelID, IoctlID);
    }

    EnterCriticalSection(&g_state.lock);

    if (IoctlID != READ_VBATT && !is_channel_valid(ChannelID)) {
        rc = ERR_INVALID_CHANNEL_ID;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Invalid channel ID");
        log_result("PassThruIoctl", rc, "invalid channel id");
        return rc;
    }

    if (IoctlID == READ_VBATT && !is_device_valid(1UL)) {
        rc = ERR_DEVICE_NOT_CONNECTED;
        LeaveCriticalSection(&g_state.lock);
        set_last_error("Device not open");
        log_result("PassThruIoctl", rc, "device not open");
        return rc;
    }

    switch (IoctlID) {
        case CLEAR_RX_BUFFER:
            if (!PurgeComm(g_state.serial, PURGE_RXABORT | PURGE_RXCLEAR)) {
                rc = ERR_FAILED;
                LeaveCriticalSection(&g_state.lock);
                set_last_error("Failed to clear RX buffer");
                log_result("PassThruIoctl", rc, "CLEAR_RX_BUFFER failed");
                return rc;
            }
            clear_rx_line_queue();
            rc = STATUS_NOERROR;
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            log_result("PassThruIoctl", rc, "CLEAR_RX_BUFFER done");
            return rc;

        case CLEAR_TX_BUFFER:
            if (!PurgeComm(g_state.serial, PURGE_TXABORT | PURGE_TXCLEAR)) {
                rc = ERR_FAILED;
                LeaveCriticalSection(&g_state.lock);
                set_last_error("Failed to clear TX buffer");
                log_result("PassThruIoctl", rc, "CLEAR_TX_BUFFER failed");
                return rc;
            }
            rc = STATUS_NOERROR;
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            log_result("PassThruIoctl", rc, "CLEAR_TX_BUFFER done");
            return rc;

        case READ_VBATT:
            if (pOutput == NULL) {
                rc = ERR_NULL_PARAMETER;
                LeaveCriticalSection(&g_state.lock);
                set_last_error("READ_VBATT output is NULL");
                log_result("PassThruIoctl", rc, "READ_VBATT output NULL");
                return rc;
            }
            *((unsigned long *)pOutput) = 12000UL;
            if (g_state.log_level >= LOG_LEVEL_DEBUG) {
                log_message(LOG_LEVEL_DEBUG, "PassThruIoctl", "READ_VBATT output=%lu", *((unsigned long *)pOutput));
            }
            rc = STATUS_NOERROR;
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            log_result("PassThruIoctl", rc, "READ_VBATT=12000");
            return rc;

        case GET_CONFIG:
        {
            unsigned long i;
            SCONFIG_LIST *cfg = (SCONFIG_LIST *)pInput;
            if (cfg == NULL || cfg->ConfigPtr == NULL) {
                rc = ERR_NULL_PARAMETER;
                set_last_error("GET_CONFIG args are NULL");
                LeaveCriticalSection(&g_state.lock);
                log_result("PassThruIoctl", rc, "GET_CONFIG args are NULL");
                return rc;
            }
            log_sconfig_list("PassThruIoctl", "GET_CONFIG input", cfg);

            for (i = 0; i < cfg->NumOfParams; ++i) {
                if (cfg->ConfigPtr[i].Parameter == DATA_RATE) {
                    cfg->ConfigPtr[i].Value = g_state.can_baud;
                } else {
                    rc = ERR_NOT_SUPPORTED;
                    LeaveCriticalSection(&g_state.lock);
                    set_last_error("Unsupported config parameter");
                    log_result("PassThruIoctl", rc, "GET_CONFIG unsupported parameter");
                    return rc;
                }
            }
            rc = STATUS_NOERROR;
            set_last_error("No error");
            LeaveCriticalSection(&g_state.lock);
            log_result("PassThruIoctl", rc, "GET_CONFIG done");
            return rc;
        }

        case SET_CONFIG:
        {
            unsigned long i;
            int unsupported_seen = 0;
            SCONFIG_LIST *cfg = (SCONFIG_LIST *)pInput;
            if (cfg == NULL || cfg->ConfigPtr == NULL) {
                rc = ERR_NULL_PARAMETER;
                set_last_error("SET_CONFIG args are NULL");
                LeaveCriticalSection(&g_state.lock);
                log_result("PassThruIoctl", rc, "SET_CONFIG args are NULL");
                return rc;
            }
            log_sconfig_list("PassThruIoctl", "SET_CONFIG input", cfg);

            for (i = 0; i < cfg->NumOfParams; ++i) {
                if (cfg->ConfigPtr[i].Parameter == DATA_RATE) {
                    g_state.can_baud = cfg->ConfigPtr[i].Value;
                } else if (cfg->ConfigPtr[i].Parameter == ISO15765_BS) {
                    g_state.iso15765_bs = cfg->ConfigPtr[i].Value & 0xFFUL;
                } else if (cfg->ConfigPtr[i].Parameter == ISO15765_STMIN) {
                    g_state.iso15765_stmin = cfg->ConfigPtr[i].Value & 0xFFUL;
                } else {
                    unsupported_seen = 1;
                }
            }

            if (unsupported_seen) {
                log_message(LOG_LEVEL_WARN, "PassThruIoctl", "SET_CONFIG ignored unsupported parameters");
            }

            rc = STATUS_NOERROR;
            set_last_error(unsupported_seen ? "Some config parameters ignored" : "No error");
            LeaveCriticalSection(&g_state.lock);
            log_result("PassThruIoctl", rc, "SET_CONFIG done");
            return rc;
        }

        default:
            rc = ERR_INVALID_IOCTL_ID;
            LeaveCriticalSection(&g_state.lock);
            set_last_error("Unsupported Ioctl ID");
            log_result("PassThruIoctl", rc, "unsupported ioctl id");
            return rc;
    }
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved)
{
    (void)lpReserved;
    char module_dir[MAX_PATH];
    char ini_path[MAX_PATH];

    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            module_dir[0] = '\0';
            ini_path[0] = '\0';
            if (get_module_directory(module_dir, sizeof(module_dir))) {
                snprintf(ini_path, sizeof(ini_path), "%s\\j2534_slcan.ini", module_dir);
            } else {
                snprintf(ini_path, sizeof(ini_path), "j2534_slcan.ini");
            }
            ini_path[sizeof(ini_path) - 1] = '\0';

            g_state.module = hinstDLL;
            g_state.serial = INVALID_HANDLE_VALUE;
            g_state.device_open = 0;
            g_state.channel_id = 0;
            g_state.protocol_id = 0;
            g_state.can_baud = 500000UL;
            g_state.serial_baud = 115200UL;
            g_state.next_filter_id = 1UL;
            ZeroMemory(g_state.filters, sizeof(g_state.filters));
            g_state.iso15765_bs = 0UL;
            g_state.iso15765_stmin = 0UL;
            clear_rx_line_queue();
            g_state.periodic_thread = NULL;
            g_state.periodic_wake_event = NULL;
            g_state.periodic_shutdown = 0;
            g_state.next_periodic_id = 1UL;
            ZeroMemory(g_state.periodic_msgs, sizeof(g_state.periodic_msgs));
            g_state.log_level = LOG_LEVEL_OFF;
            g_state.log_file[0] = '\0';
            load_log_settings(module_dir, ini_path);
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
