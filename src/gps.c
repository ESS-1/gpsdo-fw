#include "gps.h"
#include "LCD.h"
#include "main.h"
#include "menu.h"
#include "stm32f1xx_hal_uart.h"
#include "usart.h"
#include "eeprom.h"
#include "frequency.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <math.h>

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))

#define MAX_GPS_LINE        512
#define GPS_LOCATOR_SIZE    8

char     gps_line[MAX_GPS_LINE];
char     gps_time[9]      = { '\0' };
char     gps_date[9]      = { ' ', ' ', '/', ' ', ' ', '/', ' ', ' ', '\0' };
char     gps_latitude[9]  = { '\0' };
char     gps_longitude[9] = { '\0' };
char     gps_n_s[2]       = { '\0' };
char     gps_e_w[2]       = { '\0' };
double   gps_msl_altitude;
double   gps_geoid_separation;
double   gps_latitude_double  = 0;
double   gps_longitude_double = 0;
char     gps_locator[GPS_LOCATOR_SIZE+1];

char     gps_hdop[9]      = { '\0' };
char     gps_last_frame[9]= { '\0' };
bool     gps_last_frame_changed = false;
uint8_t  num_sats         = 0;
uint32_t gga_frames       = 0;
size_t   gps_line_len     = 0;

static uint32_t gps_bin_bytes_left = 0;
static bool     gps_frame_received = false;
static bool     gps_idle_noise     = false;

gps_model_type  gps_model       = GPS_MODEL_UNKNOWN;
date_format     gps_date_format = DATE_FORMAT_UTC;

// Store last frame receive time
uint32_t last_frame_receive_time = 0;

uint32_t gps_invalid_frames      = 0;
uint32_t gps_fifo_overflow_gps   = 0;
uint32_t gps_fifo_overflow_comm  = 0;

volatile bool gps_comm_send_pgdox = true;
uint32_t gps_last_pgdos_generated_sec = 0;

// Indicates whether this is the first GPS UART RX after an MCU or UART reset.
// When 'true', errors are cleared because the GPS module sends data before
// UART initialization, which causes frame or noise errors.
static volatile bool gps_first_gps_uart_rx = false;
static volatile bool gps_first_comm_uart_rx = false;

#define FIFO_BUFFER_SIZE 1024

#if FIFO_BUFFER_SIZE == 0
#error "FIFO_BUFFER_SIZE must not be zero"
#elif (FIFO_BUFFER_SIZE & (FIFO_BUFFER_SIZE - 1u)) != 0
#warning "FIFO_BUFFER_SIZE is not a power of two; modulo may be slower"
#endif

typedef struct {
    uint8_t buffer[FIFO_BUFFER_SIZE];
    size_t  read;
    size_t  write;
} fifo_buffer_t;

static volatile fifo_buffer_t fifo_buffer_gps  = { 0 };
static volatile fifo_buffer_t fifo_buffer_comm = { 0 };

static inline size_t fifo_next(size_t index)
{
    return (index + 1u) % FIFO_BUFFER_SIZE;
}

static inline bool fifo_write(volatile fifo_buffer_t* fifo, const uint8_t c)
{
    size_t next = fifo_next(fifo->write);
    if (next == fifo->read) {
        return false;
    }
    fifo->buffer[fifo->write] = c;
    fifo->write               = next;
    return true;
}

static inline bool fifo_read(volatile fifo_buffer_t* fifo, uint8_t* c)
{
    if (fifo->read == fifo->write) {
        return false;
    }
    *c         = fifo->buffer[fifo->read];
    fifo->read = fifo_next(fifo->read);

    return true;
}

#define GPS_RX_BUFFER_SIZE  48
#define COMM_RX_BUFFER_SIZE 48

volatile uint8_t gps_it_buf[GPS_RX_BUFFER_SIZE];
volatile uint8_t comm_it_buf[COMM_RX_BUFFER_SIZE];
static uint16_t gps_rx_processed = 0;
static uint16_t comm_rx_processed = 0;

static void gps_start_gps_rx()
{
    gps_rx_processed = 0;
    if (HAL_UARTEx_ReceiveToIdle_DMA(&huart3, (uint8_t*)gps_it_buf, GPS_RX_BUFFER_SIZE) != HAL_OK) {
        Error_Handler();
    }
}

static void gps_start_comm_rx()
{
    comm_rx_processed = 0;
    if (HAL_UARTEx_ReceiveToIdle_DMA(&huart2, (uint8_t*)comm_it_buf, COMM_RX_BUFFER_SIZE) != HAL_OK) {
        Error_Handler();
    }
}

// ATGM336H set baudrate commands
static const char * const atgm336h_baudcommands[] = {
    "$PCAS01,1*1D\r\n",     // 9600bps
    "$PCAS01,2*1E\r\n",     // 19200bps
    "$PCAS01,3*1F\r\n",     // 38400bps
    "$PCAS01,4*18\r\n",     // 57600bps
    "$PCAS01,5*19\r\n"      // 115200bps
};

// NEO-6M set baudrate commands (UBX-CFG-PRT, UART1, 8N1, UBX+NMEA+RTCM in, UBX+NMEA out)
static const uint8_t neo6m_baudcommands[][28] = {
    { 0xB5u, 0x62u, 0x06u, 0x00u, 0x14u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0xD0u, 0x08u, 0x00u, 0x00u, 0x80u, 0x25u, 0x00u, 0x00u, 0x07u, 0x00u, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xA2u, 0xB5u }, // 9600bps
    { 0xB5u, 0x62u, 0x06u, 0x00u, 0x14u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0xD0u, 0x08u, 0x00u, 0x00u, 0x00u, 0x4Bu, 0x00u, 0x00u, 0x07u, 0x00u, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x48u, 0x57u }, // 19200bps
    { 0xB5u, 0x62u, 0x06u, 0x00u, 0x14u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0xD0u, 0x08u, 0x00u, 0x00u, 0x00u, 0x96u, 0x00u, 0x00u, 0x07u, 0x00u, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x93u, 0x90u }, // 38400bps
    { 0xB5u, 0x62u, 0x06u, 0x00u, 0x14u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0xD0u, 0x08u, 0x00u, 0x00u, 0x00u, 0xE1u, 0x00u, 0x00u, 0x07u, 0x00u, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xDEu, 0xC9u }, // 57600bps
    { 0xB5u, 0x62u, 0x06u, 0x00u, 0x14u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0xD0u, 0x08u, 0x00u, 0x00u, 0x00u, 0xC2u, 0x01u, 0x00u, 0x07u, 0x00u, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xC0u, 0x7Eu }, // 115200bps
};

// NEO-M9N set baudrate commands (UBX-CFG-VALSET, CFG-UART1-BAUDRATE, RAM | BBR)
static const uint8_t neom9n_baudcommands[][20] = {
    { 0xB5u, 0x62u, 0x06u, 0x8Au, 0x0Cu, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x01u, 0x00u, 0x52u, 0x40u, 0x80u, 0x25u, 0x00u, 0x00u, 0xD7u, 0xE2u }, // 9600bps
    { 0xB5u, 0x62u, 0x06u, 0x8Au, 0x0Cu, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x01u, 0x00u, 0x52u, 0x40u, 0x00u, 0x4Bu, 0x00u, 0x00u, 0x7Du, 0x54u }, // 19200bps
    { 0xB5u, 0x62u, 0x06u, 0x8Au, 0x0Cu, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x01u, 0x00u, 0x52u, 0x40u, 0x00u, 0x96u, 0x00u, 0x00u, 0xC8u, 0x35u }, // 38400bps
    { 0xB5u, 0x62u, 0x06u, 0x8Au, 0x0Cu, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x01u, 0x00u, 0x52u, 0x40u, 0x00u, 0xE1u, 0x00u, 0x00u, 0x13u, 0x16u }, // 57600bps
    { 0xB5u, 0x62u, 0x06u, 0x8Au, 0x0Cu, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x01u, 0x00u, 0x52u, 0x40u, 0x00u, 0xC2u, 0x01u, 0x00u, 0xF5u, 0xBBu }, // 115200bps
    { 0xB5u, 0x62u, 0x06u, 0x8Au, 0x0Cu, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x01u, 0x00u, 0x52u, 0x40u, 0x00u, 0x84u, 0x03u, 0x00u, 0xB9u, 0x05u }, // 230400bps
    { 0xB5u, 0x62u, 0x06u, 0x8Au, 0x0Cu, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x01u, 0x00u, 0x52u, 0x40u, 0x00u, 0x08u, 0x07u, 0x00u, 0x41u, 0x99u }, // 460800bps
    { 0xB5u, 0x62u, 0x06u, 0x8Au, 0x0Cu, 0x00u, 0x00u, 0x03u, 0x00u, 0x00u, 0x01u, 0x00u, 0x52u, 0x40u, 0x00u, 0x10u, 0x0Eu, 0x00u, 0x50u, 0xBFu }, // 921600bps
};

// Allystar set baudrate commands (CFG-PRT, UART0)
static const uint8_t allystar_baudcommands[][16] = {
    { 0xF1u, 0xD9u, 0x06u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x80u, 0x25u, 0x00u, 0x00u, 0xB3u, 0x07u }, // 9600bps
    { 0xF1u, 0xD9u, 0x06u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x4Bu, 0x00u, 0x00u, 0x59u, 0x79u }, // 19200bps
    { 0xF1u, 0xD9u, 0x06u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x96u, 0x00u, 0x00u, 0xA4u, 0x5Au }, // 38400bps
    { 0xF1u, 0xD9u, 0x06u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xE1u, 0x00u, 0x00u, 0xEFu, 0x3Bu }, // 57600bps
    { 0xF1u, 0xD9u, 0x06u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xC2u, 0x01u, 0x00u, 0xD1u, 0xE0u }, // 115200bps
    { 0xF1u, 0xD9u, 0x06u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x84u, 0x03u, 0x00u, 0x95u, 0x2Au }, // 230400bps
    { 0xF1u, 0xD9u, 0x06u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x08u, 0x07u, 0x00u, 0x1Du, 0xBEu }, // 460800bps
    { 0xF1u, 0xD9u, 0x06u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x10u, 0x0Eu, 0x00u, 0x2Cu, 0xE4u }, // 921600bps
};

static void gps_sendcommand(const uint8_t* cmd, size_t len)
{
    while (huart3.gState != HAL_UART_STATE_READY);
    HAL_UART_Transmit_DMA(&huart3, cmd, len);
    // Wait for transfer completed
    while (huart3.gState != HAL_UART_STATE_READY);
}

static int gps_baudrate_index(uint32_t baudrate)
{
    switch (baudrate) {
        case 9600:   return 0;
        case 19200:  return 1;
        case 38400:  return 2;
        case 57600:  return 3;
        case 115200: return 4;
        case 230400: return 5;
        case 460800: return 6;
        case 921600: return 7;
        default:     return -1;
    }
}

int gps_change_module_baudrate(uint32_t baudrate)
{
    int idx = gps_baudrate_index(baudrate);
    const uint8_t* command = NULL;
    size_t len = 0;

    switch (ee_storage.gps_model)
    {
        case GPS_MODEL_ATGM336H:
            if (idx < 0 || idx >= (int)ARRAY_SIZE(atgm336h_baudcommands)) {
                return -1;
            }
            command = (const uint8_t*)atgm336h_baudcommands[idx];
            len     = strlen(atgm336h_baudcommands[idx]);
            break;

        case GPS_MODEL_NEO6M:
            if (idx < 0 || idx >= (int)ARRAY_SIZE(neo6m_baudcommands)) {
                return -1;
            }
            command = neo6m_baudcommands[idx];
            len     = sizeof(neo6m_baudcommands[idx]);
            break;

        case GPS_MODEL_NEOM9N:
            if (idx < 0 || idx >= (int)ARRAY_SIZE(neom9n_baudcommands)) {
                return -1;
            }
            command = neom9n_baudcommands[idx];
            len     = sizeof(neom9n_baudcommands[idx]);
            break;

        case GPS_MODEL_ALLYSTAR:
            if (idx < 0 || idx >= (int)ARRAY_SIZE(allystar_baudcommands)) {
                return -1;
            }
            command = allystar_baudcommands[idx];
            len     = sizeof(allystar_baudcommands[idx]);
            break;

        case GPS_MODEL_UNKNOWN:
        default:
            break;
    }

    if (command != NULL) {
        // Stop RX before changing module baud rate so incoming bytes at the new rate
        // during the switch delay do not trigger UART framing/noise error aborts.
        HAL_UART_AbortReceive(&huart3);
        gps_sendcommand(command, len);
        // Wait for the GPS module to process the baud rate change command
        // and allow the physical RX/TX lines to stabilize (critical for STM32 clones)
        HAL_Delay(30);
    }

    return 0;
}

static void gps_reconfigure_uart(UART_HandleTypeDef *huart, uint32_t baudrate)
{
    // Wait for HAL to finish transmission
    while (huart->gState != HAL_UART_STATE_READY);

    // Wait for the hardware transmitter to physically send the last bit
    while (__HAL_UART_GET_FLAG(huart, UART_FLAG_TC) == RESET);

    // De-initialize UART
    HAL_UART_DeInit(huart);

    // Configure new baud rate
    huart->Init.BaudRate     = baudrate;
    huart->Init.WordLength   = UART_WORDLENGTH_8B;
    huart->Init.StopBits     = UART_STOPBITS_1;
    huart->Init.Parity       = UART_PARITY_NONE;
    huart->Init.Mode         = UART_MODE_TX_RX;
    huart->Init.HwFlowCtl    = UART_HWCONTROL_NONE;
    huart->Init.OverSampling = UART_OVERSAMPLING_16;
    if (HAL_UART_Init(huart) != HAL_OK) {
      Error_Handler();
    }
}

static void gps_reset_parser(void)
{
    gps_line_len       = 0u;
    gps_bin_bytes_left = 0u;
    gps_frame_received = false;
    gps_idle_noise     = false;
}

void gps_reconfigure_gps_uart(uint32_t baudrate)
{
    gps_reconfigure_uart(&huart3, baudrate);
    gps_first_gps_uart_rx = true;
    gps_reset_parser();
    gps_start_gps_rx();
}

void gps_reconfigure_comm_uart(uint32_t baudrate)
{
    gps_reconfigure_uart(&huart2, baudrate);
    gps_first_comm_uart_rx = true;
    gps_start_comm_rx();
}

static void gps_handle_rx_data(volatile fifo_buffer_t* fifo, volatile uint8_t* buffer,
                               uint16_t buffer_size, uint16_t size, uint16_t* processed,
                               uint32_t* overflow_count)
{
    if (size >= *processed) {
        for (uint16_t i = *processed; i < size; i++) {
            if (!fifo_write(fifo, buffer[i])) {
                ++*overflow_count;
            }
        }
    } else {
        for (uint16_t i = *processed; i < buffer_size; i++) {
            if (!fifo_write(fifo, buffer[i])) {
                ++*overflow_count;
            }
        }
        for (uint16_t i = 0; i < size; i++) {
            if (!fifo_write(fifo, buffer[i])) {
                ++*overflow_count;
            }
        }
    }
    *processed = size;
}

void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef* huart, uint16_t size)
{
    if (huart == &huart3) {
        gps_handle_rx_data(&fifo_buffer_gps, gps_it_buf, GPS_RX_BUFFER_SIZE,
                           size, &gps_rx_processed, &gps_fifo_overflow_gps);
        gps_first_gps_uart_rx = false;
    } else if (huart == &huart2) {
        gps_handle_rx_data(&fifo_buffer_comm, comm_it_buf, COMM_RX_BUFFER_SIZE,
                           size, &comm_rx_processed, &gps_fifo_overflow_comm);
        gps_first_comm_uart_rx = false;
    }
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef* huart)
{
    if (huart == &huart3 && gps_first_gps_uart_rx) {
        // This is the first GPS UART RX after an MCU or UART reset.
        // Error likely occurred because the GPS module sent data before UART initialization.
        // This is an expected situation, so we only need to restart the RX.
        HAL_UART_DMAStop(huart);
        gps_start_gps_rx();
    } else if (huart == &huart2 && gps_first_comm_uart_rx) {
        HAL_UART_DMAStop(huart);
        gps_start_comm_rx();
    }
}

void gps_start_it()
{
    gps_first_gps_uart_rx = true;
    gps_first_comm_uart_rx = true;
    gps_start_gps_rx();
    gps_start_comm_rx();
}

static double gps_parse_coordinate(char* nmea_string, char* coord_string, size_t size)
{
    double result = 0;
    char* dot_substring = nmea_string != NULL ? strstr(nmea_string, ".") : NULL;
    if(dot_substring != NULL)
    {
        uint8_t i = 0;
        uint8_t j = 0;
        bool lead = true;
        while(nmea_string[i] != 0 && j < (size-1))
        {
            if(nmea_string[i] != '.' && (nmea_string[i] != '0'||!lead))
            {
                coord_string[j] = nmea_string[i];
                j++;
                lead = false;
            }
            i++;
        }
        coord_string[j] = 0;
        // Parse value and convert to decimal
        int dot_position = dot_substring - nmea_string;
        int len = strlen(nmea_string);
        if(dot_position >= 2 && dot_position <= 5 && len < 16)
        {
            char gps_buffer[16];
            int buff_len = len-(dot_position-2);
            strncpy(gps_buffer, nmea_string+(dot_position-2),buff_len);
            gps_buffer[buff_len] = 0; // Terminate string
            double mins = atof(gps_buffer);
            buff_len = dot_position-2;
            strncpy(gps_buffer, nmea_string, buff_len);
            gps_buffer[buff_len] = 0; // Terminate string
            int deg = atoi(gps_buffer);
            result = deg + mins/60;
        }
    }
    return result;
}

static char gps_letterize(int x) {
    return (char) x + 65;
}

static void gps_compute_locator(double lat, double lon) {
    double LON_F[]={20,2.0,0.083333,0.008333};
    double LAT_F[]={10,1.0,0.0416665,0.004166};
    int i;
    lon += 180;
    lat += 90;

    for (i = 0; i < GPS_LOCATOR_SIZE/2; i++){
        if (i % 2 == 1) {
            gps_locator[i*2] = (char) (lon/LON_F[i] + '0');
            gps_locator[i*2+1] = (char) (lat/LAT_F[i] + '0');
        } else {
            gps_locator[i*2] = gps_letterize((int) (lon/LON_F[i]));
            gps_locator[i*2+1] = gps_letterize((int) (lat/LAT_F[i]));
        }
        lon = fmod(lon, LON_F[i]);
        lat = fmod(lat, LAT_F[i]);
    }
    gps_locator[i*2]=0;
}

static bool change_time(char* time_source, char* time_dest, int correction, int max_value)
{
    bool overlap = false;
    int value = (10*(time_source[0]-'0')) + (time_source[1]-'0') + correction;
    if(value > max_value)
    {
        value = 0;
        overlap = true;
    }
    time_dest[0] = (char)((value/10)+'0');
    time_dest[1] = (char)((value%10)+'0');
    return overlap;
}

// Maybe use X-CUBE-GNSS here?
static void gps_parse(char* line)
{
    if (strstr(line, "GGA") == line+3) 
    {
        char* pch = strsep(&line, ",");

        pch = strsep(&line, ","); // Time

        if (pch != NULL && strlen(pch) >= 6)
        {
            // GPSDO screen is updated once every second, when receiving the PPS signal
            // BUT, the GGA frame is received a fraction of second AFTER the PPS pulse
            // To achieve accurate time display, we will add one second to the received time
            // to compensate this delay

            // Let's start with seconds value, to propagate overlap to minutes and hours if needed
            bool overlap = change_time(pch+4,gps_time+6,1,59);
            if(overlap)
            {   // Need to propagate overlap to minutes
                overlap = change_time(pch+2,gps_time+3,1,59);
            }
            else
            {
                gps_time[3] = pch[2];
                gps_time[4] = pch[3];
            }

            if (gps_time_offset == 0 && !overlap) 
            {   // Leave hour unchanged
              gps_time[0] = pch[0];
              gps_time[1] = pch[1];
            } 
            else 
            {   // Need to fix hour
                char p0 = pch[0] - '0';
                char p1 = pch[1] - '0';
                int hour = p0 * 10 + p1;
                int relative_hour = (hour + (int)gps_time_offset);
                if(overlap)
                {   // Propagate second / minute overlap
                    relative_hour+=1;
                }
                if(relative_hour >= 24)
                {
                    hour = relative_hour - 24;
                    gps_day_offset = 1;
                }
                else if(relative_hour < 0)
                {
                    hour = relative_hour + 24;
                    gps_day_offset = -1;
                }
                else
                {
                    hour = relative_hour;
                    gps_day_offset = 0;
                }
                gps_time[0] = (char)((hour / 10) + '0');
                gps_time[1] = (char)((hour % 10) + '0');
            }

            // Add separators
            gps_time[2] = ':';
            gps_time[5] = ':';
            // Terminate time string
            gps_time[8] = '\0';

            pch = strsep(&line, ","); // Latitude
            gps_latitude_double = gps_parse_coordinate(pch,gps_latitude,sizeof(gps_latitude));
            pch = strsep(&line, ","); // N/S
            if(pch!=NULL && strlen(pch)<sizeof(gps_n_s))
            {
                strcpy(gps_n_s,pch);
                if(gps_n_s[0] == 'S')
                    gps_latitude_double*=-1;
            }
            pch = strsep(&line, ","); // Longitude
            gps_longitude_double = gps_parse_coordinate(pch,gps_longitude,sizeof(gps_longitude));
            pch = strsep(&line, ","); // E/W
            if(pch!=NULL && strlen(pch)<sizeof(gps_e_w))
            {
                strcpy(gps_e_w,pch);
                if(gps_e_w[0] == 'W')
                    gps_longitude_double*=-1;
            }
            gps_compute_locator(gps_latitude_double,gps_longitude_double);
            strsep(&line, ","); // Fix

            pch = strsep(&line, ","); // Num sats used
            num_sats = pch != NULL ? atoi(pch) : 0;

            pch = strsep(&line, ","); // HDOP
            if(pch!=NULL && strlen(pch)<sizeof(gps_hdop))
            {
                strcpy(gps_hdop,pch);
            }

            pch = strsep(&line, ","); // MSL Elevation
            gps_msl_altitude = pch != NULL ? atof(pch) : 0.0;
            strsep(&line, ","); // Unit
            pch = strsep(&line, ","); // Geoid Separation
            gps_geoid_separation = pch != NULL ? atof(pch) : 0.0;
            // strsep(&line, ","); // Unit

            gga_frames++;
        }
    } 
    else if (strstr(line, "RMC") == line+3) 
    {
        char* pch = strsep(&line, ",");

        pch = strsep(&line, ","); // Time
        pch = strsep(&line, ","); // Alert
        pch = strsep(&line, ","); // Latitude
        pch = strsep(&line, ","); // N/S
        pch = strsep(&line, ","); // Longitude
        pch = strsep(&line, ","); // E/W
        pch = strsep(&line, ","); // Speed
        pch = strsep(&line, ","); // Orientation
        pch = strsep(&line, ","); // Date

        if(pch!=NULL && strlen(pch)>=6)
        {   // Ignore empty dates
            char day0;
            char day1;
            char month0;
            char month1;
            char year0;
            char year1;
            if (gps_time_offset == 0) {
                day0 = pch[0];
                day1 = pch[1];
                month0 = pch[2];
                month1 = pch[3];
                year0 = pch[4];
                year1 = pch[5];
            } else {
                char d0 = pch[0] - '0';
                char d1 = pch[1] - '0';
                char m0 = pch[2] - '0';
                char m1 = pch[3] - '0';
                char y0 = pch[4] - '0';
                char y1 = pch[5] - '0';
                int day   = d0 * 10 + d1;
                int month = m0 * 10 + m1;
                int year  = y0 * 10 + y1;
                day += gps_day_offset;
                // Quick and dirty poor man's Gregorian calendar handling
                bool is_leap_year = ((year % 4) == 0);
                if((day > (is_leap_year ? 29 : 28)) && month == 2)
                {   // Case of February
                    day = 1;
                    month = 3;
                }
                else if(day > 31 && month == 12)
                {   // Need to change year
                    day = 1;
                    month = 1;
                    year += 1;
                }
                else if( (day > 30 && (month == 4 || month == 6 || month == 9 || month == 11)) ||
                         (day > 31))
                {   // Case of other months with 30 or 31 days
                    day = 1;
                    month++;
                }
                else if(day < 1)
                {
                    if(month == 1)
                    {   // Need to change year
                        day = 31;
                        month = 12;
                        year--;
                    }
                    else if(month == 3)
                    {   // Case of february
                        day = is_leap_year ? 29 : 28;
                        month--;
                    }
                    else if(month == 2 || month == 4 || month == 6 ||month == 8 || month == 9 || month == 11)
                    {   // Months after a 31 day month
                        day = 31;
                        month--;
                    }
                    else
                    {   // Months after a 30 day month
                        day = 30;
                        month--;
                    }
                }
                day0   = (char)((day   / 10) + '0');
                day1   = (char)((day   % 10) + '0');
                month0 = (char)((month / 10) + '0');
                month1 = (char)((month % 10) + '0');
                year0  = (char)((year  / 10) + '0');
                year1  = (char)((year  % 10) + '0');
            }
            switch(gps_date_format)
            {
                case DATE_FORMAT_UTC:
                case DATE_FORMAT_UTC_DOT:
                default:
                    gps_date[0] = day0;
                    gps_date[1] = day1;
                    gps_date[3] = month0;
                    gps_date[4] = month1;
                    gps_date[6] = year0;
                    gps_date[7] = year1;
                    break;
                case DATE_FORMAT_US:
                    gps_date[0] = month0;
                    gps_date[1] = month1;
                    gps_date[3] = day0;
                    gps_date[4] = day1;
                    gps_date[6] = year0;
                    gps_date[7] = year1;
                    break;
                case DATE_FORMAT_ISO:
                case DATE_FORMAT_ISO_DASH:
                    gps_date[0] = year0;
                    gps_date[1] = year1;
                    gps_date[3] = month0;
                    gps_date[4] = month1;
                    gps_date[6] = day0;
                    gps_date[7] = day1;
                    break;
            }
            switch(gps_date_format)
            {
                default:
                    gps_date[2] = '/';
                    gps_date[5] = '/';
                    break;
                case DATE_FORMAT_UTC_DOT:
                    gps_date[2] = '.';
                    gps_date[5] = '.';
                    break;
                case DATE_FORMAT_ISO_DASH:
                    gps_date[2] = '-';
                    gps_date[5] = '-';
                    break;
            }
            gps_date[8] = '\0';
        }
    }
    else if ((gps_model == GPS_MODEL_UNKNOWN) && strstr(line, "TXT") == line+3) 
    {
        bool model_found = false;
        if (strstr(line, "AT6558F-5N")) {
            // this is ATGM336H module
            gps_model = GPS_MODEL_ATGM336H;
            model_found = true;
        }
        else if(strstr(line, "HW UBX-G"))
        {
            gps_model = GPS_MODEL_NEO6M;
            model_found = true;
        }
        else if(strstr(line, "HW UBX 9"))
        {
            gps_model = GPS_MODEL_NEOM9N;
            model_found = true;
        }
        if(model_found && (ee_storage.gps_model != gps_model))
        {   // Save changes
            ee_storage.gps_model = gps_model;
            on_config_changed();
        }
    }
}

static bool gps_is_valid(const char* line)
{
    // Check the basic structure
    if (line == NULL || line[0] != '$') {
        return false;
    }

    const char *ptr = line + 1; // Skip the '$' sign
    unsigned char calculated_checksum = 0;

    // XOR all characters until '*' is found
    while (*ptr != '*' && *ptr != '\0') {
        calculated_checksum ^= (unsigned char)*ptr;
        ++ptr;
    }

    // If we reached the end of the string without finding '*'
    if (*ptr == '\0') {
        return false;
    }

    // Read the expected checksum from the string (after '*')
    ++ptr; // Skip the '*' sign

    // Convert hex string to a numeric value
    unsigned long received_checksum = strtoul(ptr, NULL, 16);

    // Compare the calculated checksum with the received one
    return (unsigned char)received_checksum == calculated_checksum;
}

static void gps_process(char* line)
{
    // Validate and parse the frame
    if (gps_is_valid(line)) {
        gps_parse(line);
    } else {
        ++gps_invalid_frames;
    }

    // Store last received frame for debug purpose
    if(strlen(line)>(sizeof(gps_last_frame)+3))
    {
        strncpy(gps_last_frame,line+3,sizeof(gps_last_frame)-1);
        gps_last_frame_changed = true;
    }
}

static char gps_hex_digit(uint8_t value)
{
    static const char digits[] = "0123456789ABCDEF";
    return digits[value & 0x0Fu];
}

static uint8_t gps_sat_u8(uint32_t value)
{
    return (value > 0xFFu) ? 0xFFu : (uint8_t)value;
}

static bool gps_add_pgdos_frame(uint8_t *buffer, size_t buffer_size, size_t *bytes_written)
{
    if (bytes_written != NULL) {
        *bytes_written = 0u;
    }

    if (buffer == NULL || buffer_size == 0u) {
        return false;
    }

    char device_state = frequency_adjustment_allowed() ? '+' : 'W';
    char gps_state    = gps_lock_status ? '+' : 'N';

    // Format $PGDOS frame
    int payload_len = snprintf(
        (char *)buffer,
        buffer_size,
        "$PGDOS,%c%c,%08"PRIX32",%02X,%08"PRIX32",%08"PRIX32",%04"PRIX16",%02X%02X%02X",
        device_state,
        gps_state,
        device_uptime,
        num_sats,
        (uint32_t)frequency_get_ppb(),
        (uint32_t)frequency_get_inst_ppb(),
        (uint16_t)TIM1->CCR2,
        gps_sat_u8(gps_invalid_frames),
        gps_sat_u8(gps_fifo_overflow_gps),
        gps_sat_u8(gps_fifo_overflow_comm));

    if (payload_len < 0 || (size_t)payload_len >= buffer_size) {
        return false;
    }

    // Calculate checksum
    uint8_t checksum = 0u;
    for (size_t i = 1u; i < (size_t)payload_len; i++) {
        checksum ^= buffer[i];
    }

    size_t pos = (size_t)payload_len;
    if (pos + 5u > buffer_size) {
        return false;
    }

    buffer[pos++] = '*';
    buffer[pos++] = (uint8_t)gps_hex_digit(checksum >> 4);
    buffer[pos++] = (uint8_t)gps_hex_digit(checksum);
    buffer[pos++] = '\r';
    buffer[pos++] = '\n';

    if (bytes_written != NULL) {
        *bytes_written = pos;
    }

    return true;
}

static void gps_run_pgdos(uint8_t* buf, size_t* buf_offset, size_t buf_size)
{
    if (gps_comm_send_pgdox && (gps_last_pgdos_generated_sec != device_uptime)) {
        size_t bytes_written = 0;
        if (gps_add_pgdos_frame(buf + (*buf_offset), buf_size - (*buf_offset), &bytes_written)) {
            (*buf_offset) += bytes_written;
            gps_last_pgdos_generated_sec = device_uptime;
        }
    }
}

#define GPS_BINARY_HEADER_SIZE      6u
#define GPS_NMEA_START              ((uint8_t)'$')
#define GPS_CASIC_SYNC1             0xBAu
#define GPS_CASIC_SYNC2             0xCEu
#define GPS_UBX_SYNC1               0xB5u
#define GPS_UBX_SYNC2               0x62u
#define GPS_ASBIN_SYNC1             0xF1u
#define GPS_ASBIN_SYNC2             0xD9u
#define GPS_CASIC_LENGTH_OFFSET     2u
#define GPS_UBX_ASBIN_LENGTH_OFFSET 4u
#define GPS_CASIC_CHECKSUM_SIZE     4u
#define GPS_UBX_ASBIN_CHECKSUM_SIZE 2u

#if GPS_BINARY_HEADER_SIZE > MAX_GPS_LINE
#error "GPS binary header must fit in gps_line"
#endif

static inline bool gps_is_message_start(uint8_t c)
{
    return c == GPS_NMEA_START || c == GPS_CASIC_SYNC1 || c == GPS_UBX_SYNC1 || c == GPS_ASBIN_SYNC1;
}

static inline void gps_parser_start(uint8_t c)
{
    gps_line[0] = (char)c;
    gps_line_len = 1u;
    gps_idle_noise = false;
}

// Returns true if a complete frame has been received and processed, false otherwise.
static inline bool gps_parser_consume_byte(uint8_t c)
{
    // If we are in the middle of receiving a binary frame, just count down the remaining bytes
    if (gps_bin_bytes_left != 0u) {
        --gps_bin_bytes_left;
        if (gps_bin_bytes_left == 0u) {
            gps_frame_received = true;
            return true;
        }

        return false;
    }

    // If we are at the start of a new frame, check if the incoming byte is a valid start character
    if (gps_line_len == 0u) {
        if (gps_is_message_start(c)) {
            gps_parser_start(c);
        } else if (gps_frame_received && !gps_idle_noise) {
            ++gps_invalid_frames;
            gps_idle_noise = true;
        }
        return false;
    }

    // If we are in the middle of receiving a NMEA frame, append the byte to the line buffer
    if (gps_line[0] == GPS_NMEA_START) {
        // If we receive a new start character while in the middle of a NMEA frame, treat it as an invalid frame and start a new one
        if (gps_is_message_start(c)) {
            ++gps_invalid_frames;
            gps_parser_start(c);
        } else if (gps_line_len < MAX_GPS_LINE - 1u) {
            gps_line[gps_line_len++] = (char)c;

            // If we receive a newline character, we have a complete NMEA frame
            if (c == '\n') {
                gps_line[gps_line_len] = '\0';
                gps_process(gps_line);
                gps_line_len = 0u;
                gps_frame_received = true;
                return true;
            }
        } else {
            // If the line buffer is full, treat it as an invalid frame and reset the buffer
            ++gps_invalid_frames;
            gps_line_len = 0u;
        }
        return false;
    }

    // If we are in the middle of receiving a binary frame, check if the incoming byte is the expected second sync byte
    bool is_casic = (uint8_t)gps_line[0] == GPS_CASIC_SYNC1;

    if (gps_line_len == 1u) {
        uint8_t expected_sync2 = is_casic
            ? GPS_CASIC_SYNC2
            : (((uint8_t)gps_line[0] == GPS_UBX_SYNC1)
                ? GPS_UBX_SYNC2
                : GPS_ASBIN_SYNC2);

        if (c != expected_sync2) {
            ++gps_invalid_frames;
            gps_line_len = 0u;
            if (gps_is_message_start(c)) {
                gps_parser_start(c);
            }
            return false;
        }
    }

    // Just a sanity check to make sure we don't overflow the line buffer while receiving the binary header
    if (gps_line_len >= GPS_BINARY_HEADER_SIZE) {
        ++gps_invalid_frames;
        gps_line_len = 0u;
        return false;
    }

    // If we have received the complete binary header, calculate the payload length and set the number of bytes left to receive
    gps_line[gps_line_len++] = (char)c;
    if (gps_line_len != GPS_BINARY_HEADER_SIZE) {
        return false;
    }

    uint8_t length_offset = is_casic ? GPS_CASIC_LENGTH_OFFSET : GPS_UBX_ASBIN_LENGTH_OFFSET;
    uint16_t payload_length = (uint16_t)(uint8_t)gps_line[length_offset] |
                              ((uint16_t)(uint8_t)gps_line[length_offset + 1u] << 8);

    if (is_casic && (payload_length & 3u) != 0u) {
        ++gps_invalid_frames;
    } else {
        uint8_t checksum_size = is_casic ? GPS_CASIC_CHECKSUM_SIZE : GPS_UBX_ASBIN_CHECKSUM_SIZE;
        gps_bin_bytes_left    = (uint32_t)payload_length + checksum_size;
    }

    gps_line_len = 0u;
    return false;
}

#define SEND_BUFFER_SIZE FIFO_BUFFER_SIZE
static uint8_t send_buf[SEND_BUFFER_SIZE];
static uint8_t gps_send_buf[SEND_BUFFER_SIZE];
static uint8_t comm_send_buf[SEND_BUFFER_SIZE];

void gps_read()
{
    size_t send_size = 0;
    uint8_t c;

    while (send_size < SEND_BUFFER_SIZE && fifo_read(&fifo_buffer_gps, &c)) {
        send_buf[send_size++] = c;
        if (gps_parser_consume_byte(c)) {
            last_frame_receive_time = HAL_GetTick();

            // Try injecting a $PGDOS frame into the GPS data stream
            gps_run_pgdos(send_buf, &send_size, SEND_BUFFER_SIZE);
        }
    }

    // If no data is received from the GPS module, insert a new $PGDOS frame
    if (send_size == 0 && gps_line_len == 0 && gps_bin_bytes_left == 0u) {
        gps_run_pgdos(send_buf, &send_size, SEND_BUFFER_SIZE);
    }

    if (send_size) {
        while (huart2.gState != HAL_UART_STATE_READY)
            ;
        memcpy(gps_send_buf, send_buf, send_size);
        HAL_UART_Transmit_DMA(&huart2, gps_send_buf, send_size);
    }

    send_size = 0;
    while (send_size < SEND_BUFFER_SIZE && fifo_read(&fifo_buffer_comm, &c)) {
        send_buf[send_size++] = c;
    }

    if (send_size) {
        while (huart3.gState != HAL_UART_STATE_READY)
            ;
        memcpy(comm_send_buf, send_buf, send_size);
        HAL_UART_Transmit_DMA(&huart3, comm_send_buf, send_size);
    }
}
