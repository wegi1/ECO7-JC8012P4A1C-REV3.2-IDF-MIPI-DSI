//=====================================================================================================
#include "rtc.hpp"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <esp_timer.h>
#include <sys/stat.h>
#include <math.h>

// Naglowki FreeRTOS oraz ESP-IDF
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_cache.h"
#include "esp_log.h"
#include "driver/ledc.h"

#include "nvs_flash.h"
#include "nvs.h"
#include "esp_spiffs.h"
#include "esp_jpeg_dec.h"

// Naglowki Twojego podsystemu graficznego i sprzetu
#include "renderer.hpp"
#include "fonty.h"
#include "jd9365_lcd.h"
#include "gsl3680_touch.h"
#include "pins_config.h"
#include "rx8025t.h"
#include "wifi_ntp.hpp" // Potrzebne do synchronizacji NTP
#include "wifi_portal.hpp"

#include "esp_wifi.h"
#include "esp_netif.h"
#include "lwip/ip4_addr.h"
#include "web_manager.h"
#include "i2c_gatekeeper.h"
//=====================================================================================================

//=====================================================================================================
// Definicje dla kanału PWM
#define BACKLIGHT_GPIO 23
#define BACKLIGHT_LEDC_TIMER LEDC_TIMER_0
#define BACKLIGHT_LEDC_MODE LEDC_LOW_SPEED_MODE
#define BACKLIGHT_LEDC_CHANNEL LEDC_CHANNEL_0
#define BACKLIGHT_LEDC_DUTY_RES LEDC_TIMER_10_BIT // Rozdzielczość 10-bitowa (0 - 1023)
#define BACKLIGHT_LEDC_FREQUENCY 5000             // Częstotliwość 5 kHz
//=====================================================================================================
// Deklaracje obiektow i buforow zdefiniowanych w main.cpp
extern jd9365_lcd lcd;

// ZAMYKAMY DEKLARACJĘ DOTYKU W BLOKU ZGODNOŚCI "C":
extern gsl3680_touch touch;

extern uint16_t *fbs[2]; // Bufory ramki (framebuffer) dla wyświetlacza
extern uint8_t *jpg_scratch_buf;

uint16_t *back_buffer = NULL;
extern SemaphoreHandle_t vsync_sem;
extern volatile uint8_t active_fb_idx;

TaskHandle_t hTaskHardwareTouchDriver = NULL;

static const size_t BUFFER_SIZE = LCD_H_RES * LCD_V_RES * sizeof(uint16_t);

volatile bool is_editing_time = false;

volatile uint8_t BRIGHTNESS = 50; // Zakres 0 - 100
volatile uint8_t BRIGHTNESS_NIGHT = 20;

volatile uint32_t g_my_4h_counter = 0;
volatile bool g_trigger_auto_photo = false;
volatile int PHOTO_NR = 0;    // Zmienna globalna do przechowywania numeru aktualnego zdjęcia (1 lub 2)
static int old_seconds = 111; // Zmienna do filtrowania zbocza sekundy (Edge Detection)

SemaphoreHandle_t fb_mutex = NULL;
volatile uint16_t global_touchX = 0;
volatile uint16_t global_touchY = 0;
volatile bool global_is_touched = false;
volatile bool demo_exit_requested = false;

volatile bool ntp_read = false;
volatile bool wifi_access = false;
volatile float g_outdoor_temp = -999.0f;
volatile bool temp_read = false;
volatile bool bat_low = false;
volatile bool try_ntp = false;
volatile bool try_temp = false;

// Ustawienia pokazu slajdów (domyślne)
bool g_slide_enabled = true;
uint8_t g_slide_interval = 5;    // 5, 10, 15, 20, 30, 60 min
uint8_t g_slide_photo_count = 2; // Ile zdjęć brać do rotacji (1..max)
static const uint8_t SLIDE_INTERVALS[] = {5, 10, 15, 20, 30, 60};
static const int SLIDE_INTERVALS_COUNT = 6;
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void vTaskHardwareTouchDriver(void *pvParameters)
{
    printf("[DRIVER] Niskopoziomowy wątek sprzętowy I2C (vTaskHardwareTouchDriver) uruchomiony.\n");
    // Usypiamy go na starcie - obudzą go dopiero procedury menu jasności lub NTP
    vTaskSuspend(NULL);

    while (1)
    {
        uint16_t tx = 0;
        uint16_t ty = 0;

        // Bezpośrednie próbkowanie kontrolera dotyku na szynie I2C
        bool touched = gk_get_touch(&tx, &ty);

        if (touched)

        {
            global_touchX = tx;
            global_touchY = ty;
            global_is_touched = true;
            demo_exit_requested = true;
        }
        else
        {
            global_touchX = 0;
            global_touchY = 0;
            global_is_touched = false;
        }

        // Próbkowanie 50Hz (co 20ms) - idealne dla płynnego interfejsu
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
// Funkcja wywoływana raz w app_main() w celu rejestracji zadań w jądrze FreeRTOS
void init_RTC_subsystem(void)
{
    char test_ssid[33] = {0};
    char test_pass[65] = {0};
    // Tworzenie wątku na rdzeniu 1 (peryferyjnym)
    xTaskCreatePinnedToCore(vTaskHardwareTouchDriver, "vTaskHwTouch", 8192, NULL, 3, &hTaskHardwareTouchDriver, 1);

    // NOWOŚĆ: Montujemy dysk zanim ruszą zadania FreeRTOS
    // tu jest plik z danymi dla WiFi
    init_spiffs_storage();
    // save_wifi_credentials_to_SPIFFS("SSID", "Password"); // Zapisz dane Wi-Fi do SPIFFS (tylko raz, jeśli nie zapisano wcześniej)
    if (load_wifi_credentials_from_SPIFFS(test_ssid, sizeof(test_ssid), test_pass, sizeof(test_pass)))
    {
        printf("[SPIFFS_TEST] SUKCES! Odczytano z SPIFFS -> SSID oraz HASLO");
    }
    else
    {
        printf("[SPIFFS_TEST] BLAD! Brak danych w SPIFFS !\n");
    }

    fb_mutex = xSemaphoreCreateMutex();
    i2c_gatekeeper_init();

    xSemaphoreTake(fb_mutex, portMAX_DELAY);
    safe_clear_screen(back_buffer, 0x0000);
    flush_screen_vsync();
    xSemaphoreGive(fb_mutex);

    BRIGHTNESS = load_brightness_from_NVS(&BRIGHTNESS_NIGHT);
    set_backlight_brightness(BRIGHTNESS);

    web_manager_confirm_valid();
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void print_RTC(void)
{
    set_ntp_and_demo_menu();
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void apply_scheduled_brightness(uint8_t hour, bool force)
{
    static uint8_t last_applied_br = 255;
    uint8_t saved_day = BRIGHTNESS;
    bool is_night = (hour >= 20 || hour < 6);
    uint8_t target = is_night ? BRIGHTNESS_NIGHT : BRIGHTNESS;

    if (force || target != last_applied_br)
    {
        set_backlight_brightness(target);
        BRIGHTNESS = saved_day;
        last_applied_br = target;
    }
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void draw_hollow_rectangle_90(uint16_t *buffer, uint16_t buf_w, uint16_t buf_h,
                              uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              uint16_t thickness, uint16_t color)
{
    // 1. Górna krawędź ramki
    draw_rectangle_90(buffer, buf_w, buf_h, x, y, w, thickness, color);

    // 2. Dolna krawędź ramki
    draw_rectangle_90(buffer, buf_w, buf_h, x, y + h - thickness, w, thickness, color);

    // 3. Lewa krawędź ramki
    draw_rectangle_90(buffer, buf_w, buf_h, x, y, thickness, h, color);

    // 4. Prawa krawędź ramki
    draw_rectangle_90(buffer, buf_w, buf_h, x + w - thickness, y, thickness, h, color);
}

//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void wait_for_release(void)
{
    // Sprawdzamy stan wątku sprzętowego w tle
    eTaskState state = eTaskGetState(hTaskHardwareTouchDriver);

    // Jeśli wątek sprzętowy NIE jest zawieszony (czyli działa i sam odpytuje I2C)
    if (state != eSuspended && state != eDeleted)
    {
        // Poziom 2: Bezpiecznie czekamy na flagę w pamięci RAM
        while (global_is_touched == true)
        {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
    else
    {
        // Poziom 1: Driver w tle śpi, więc główny wątek może bezpiecznie odpytać I2C
        uint16_t dummyX = 0, dummyY = 0;
        while (gk_get_touch(&dummyX, &dummyY) == true)
        {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
// Uniwersalna funkcja do ustawiania jasności (0 - 100%)
void set_backlight_brightness(uint8_t percentage)
{
    if (percentage > 100)
        percentage = 100;
    if (percentage < 5)
        percentage = 5;
    // Przeliczenie procentów (0-100) na wartość 10-bitową (0-1023)
    uint32_t duty = (percentage * 1023) / 100;
    BRIGHTNESS = percentage;

    ledc_set_duty(BACKLIGHT_LEDC_MODE, BACKLIGHT_LEDC_CHANNEL, duty);
    ledc_update_duty(BACKLIGHT_LEDC_MODE, BACKLIGHT_LEDC_CHANNEL);

    // printf("[PWM] Jasność zmieniona na: %d%%\n", percentage);
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void reconfig_pin_bl_to_pwm(void)
{
    // 1. Konfiguracja timera LEDC - ZWRÓĆ UWAGĘ NA DOPISANE .deconfigure NA KOŃCU!
    ledc_timer_config_t ledc_timer = {
        .speed_mode = BACKLIGHT_LEDC_MODE,
        .duty_resolution = BACKLIGHT_LEDC_DUTY_RES,
        .timer_num = BACKLIGHT_LEDC_TIMER,
        .freq_hz = BACKLIGHT_LEDC_FREQUENCY,
        .clk_cfg = LEDC_AUTO_CLK,
        .deconfigure = false // <<< TA LINIA USUNIE WARNING Z LINII 819!
    };
    ledc_timer_config(&ledc_timer);

    // 2. Konfiguracja kanału LEDC - ZWRÓĆ UWAGĘ NA DOPISANE .sleep_mode ORAZ .flags NA KOŃCU!
    ledc_channel_config_t ledc_channel = {
        .gpio_num = BACKLIGHT_GPIO,
        .speed_mode = BACKLIGHT_LEDC_MODE,
        .channel = BACKLIGHT_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BACKLIGHT_LEDC_TIMER,
        .duty = 1023, // Na start ustawiamy 100% jasności (10-bit max)
        .hpoint = 0,
        .sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD, // <<< TA LINIA USUNIE WARNING O sleep_mode!
        .flags = {.output_invert = 0}                 // <<< TA LINIA USUNIE WARNING O flags!
    };
    ledc_channel_config(&ledc_channel);

    printf("[PWM] Pin 23 został pomyślnie REKONFIGUROWANY na tryb PWM (10-bit, 5kHz).\n");
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
// BEZPIECZNA INICJALIZACJA PAMIĘCI NVS (WYWOŁYWANA RAZ NA STARCIE PROJEKTU)
//=====================================================================================================
void init_NVS_system(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        // Jeśli pamięć jest uszkodzona lub ma złą wersję, czyścimy ją i stawiamy od nowa
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    printf("[NVS] Podsystem pamięci nieulotnej został pomyślnie zainicjalizowany.\n");
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
uint8_t load_brightness_from_NVS(volatile uint8_t *night_out)
{
    nvs_handle_t my_handle;
    uint8_t saved_day = 50, saved_night = 20;
    if (nvs_open("storage", NVS_READONLY, &my_handle) == ESP_OK)
    {
        if (nvs_get_u8(my_handle, "bl_light", &saved_day) != ESP_OK)
            saved_day = 50;
        if (nvs_get_u8(my_handle, "bl_night", &saved_night) != ESP_OK)
            saved_night = 20;
        nvs_close(my_handle);
    }
    if (night_out)
        *night_out = saved_night;
    return saved_day;
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void save_brightness_to_NVS(uint8_t day_val, uint8_t night_val)
{
    nvs_handle_t my_handle;
    if (nvs_open("storage", NVS_READWRITE, &my_handle) == ESP_OK)
    {
        uint8_t old_d = 255, old_n = 255;
        bool dirty = false;
        if (nvs_get_u8(my_handle, "bl_light", &old_d) != ESP_OK || old_d != day_val)
        {
            nvs_set_u8(my_handle, "bl_light", day_val);
            dirty = true;
        }
        if (nvs_get_u8(my_handle, "bl_night", &old_n) != ESP_OK || old_n != night_val)
        {
            nvs_set_u8(my_handle, "bl_night", night_val);
            dirty = true;
        }
        if (dirty)
            nvs_commit(my_handle);
        nvs_close(my_handle);
    }
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
// ZWRACA MAKSYMALNĄ LICZBĘ DNI DLA PODANEGO MIESIĄCA I ROKU (UWZGLĘDNIA LATA PRZESTĘPNE)
void init_spiffs_storage(void)
{
    printf("[SPIFFS] Inicjalizacja i montowanie partycji 'storage'...\n");

    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",        // Ścieżka dostępu w kodzie: /spiffs/
        .partition_label = "storage",  // Musi pasować do partitions.csv
        .max_files = 5,                // Maksymalna liczba otwartych plików
        .format_if_mount_failed = true // Sformatuje przy pierwszym starcie
    };

    // Rejestracja dysku w wirtualnym systemie plików
    esp_err_t ret = esp_vfs_spiffs_register(&conf);

    if (ret != ESP_OK)
    {
        if (ret == ESP_FAIL)
        {
            printf("[SPIFFS_ERROR] Nie udalo sie zamontowac ani sformatowac systemu plikow!\n");
        }
        else if (ret == ESP_ERR_NOT_FOUND)
        {
            printf("[SPIFFS_ERROR] Nie znaleziono partycji o etykiecie 'storage'!\n");
        }
        else
        {
            printf("[SPIFFS_ERROR] Blad inicjalizacji SPIFFS (%s)\n", esp_err_to_name(ret));
        }
        return;
    }

    // Pobranie informacji o wielkości dysku
    size_t total = 0, used = 0;
    ret = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret == ESP_OK)
    {
        printf("[SPIFFS_SUCCESS] Partycja zamontowana! Rozmiar: %d KB, Uzyto: %d KB\n", total / 1024, used / 1024);

        // TWARDE I JAWNE SPRAWDZENIE TWOICH ZDJĘĆ Z FOLDERU FOTOS
        FILE *f1 = fopen("/spiffs/FOTO1.jpg", "r");
        FILE *f2 = fopen("/spiffs/FOTO2.jpg", "r");

        if (f1 != NULL)
        {
            printf("[SPIFFS_TEST] SUKCES: Wykryto plik -> /spiffs/FOTO1.jpg\n");
            fclose(f1);
        }
        else
        {
            printf("[SPIFFS_TEST] BLAD: Brak pliku FOTO1.jpg na partycji Flash!\n");
        }

        if (f2 != NULL)
        {
            printf("[SPIFFS_TEST] SUKCES: Wykryto plik -> /spiffs/FOTO2.jpg\n");
            fclose(f2);
        }
        else
        {
            printf("[SPIFFS_TEST] BLAD: Brak pliku FOTO2.jpg na partycji Flash!\n");
        }
    }
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
// JEDNORAZOWY ZAPIS SSID I HASLA DO PAMIECI NIEULOTNEJ SPIFFS
bool save_wifi_credentials_to_SPIFFS(const char *ssid, const char *password)
{
    FILE *f = fopen("/spiffs/prefs.ini", "w");
    if (f == NULL)
    {
        printf("[SPIFFS_WIFI_ERROR] Nie mozna otworzyc pliku /spiffs/prefs.ini do zapisu!\n");
        return false;
    }

    // Zapisujemy SSID w pierwszej linii oraz hasło w drugiej linii
    fprintf(f, "%s\n%s\n", ssid, password);
    fclose(f); // Zawsze zamykamy plik, aby fizycznie zrzucić dane z bufora do Flash!

    printf("[SPIFFS_WIFI] Zapisano dane Wi-Fi do /spiffs/prefs.ini (SSID: %s)\n", ssid);
    return true;
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
// ODCZYT SSID I HASLA Z PLIKU /spiffs/prefs.ini
bool load_wifi_credentials_from_SPIFFS(char *ssid_out, size_t ssid_max_len, char *pass_out, size_t pass_max_len)
{
    FILE *f = fopen("/spiffs/prefs.ini", "r");
    if (f == NULL)
    {
        printf("[SPIFFS_WIFI] Brak pliku /spiffs/prefs.ini!\n");
        return false;
    }

    // Czytamy 1. linię (SSID) oraz 2. linię (Hasło)
    bool ok1 = (fgets(ssid_out, ssid_max_len, f) != NULL);
    bool ok2 = (fgets(pass_out, pass_max_len, f) != NULL);
    fclose(f);

    if (!ok1 || !ok2)
    {
        printf("[SPIFFS_WIFI] Plik /spiffs/prefs.ini jest pusty lub niekompletny!\n");
        return false;
    }

    // Bezpieczne obcięcie znaków nowej linii (\r oraz \n) z Windowsa i Linuxa
    ssid_out[strcspn(ssid_out, "\r\n")] = '\0';
    pass_out[strcspn(pass_out, "\r\n")] = '\0';

    if (strlen(ssid_out) == 0)
    {
        printf("[SPIFFS_WIFI] Pusty SSID w pliku prefs.ini!\n");
        return false;
    }

    printf("[SPIFFS_WIFI] Odczytano SSID z SPIFFS: %s\n", ssid_out);
    return true;
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void print_internal_ram_stats(const char *etap)
{
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t min_free_internal = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    printf("[SRAM_STAT - %s] Wolne teraz: %u KB (%u B) | Najmniej w historii: %u KB | Najwiekszy blok: %u KB\n",
           etap,
           free_internal / 1024,
           free_internal,
           min_free_internal / 1024,
           largest_block / 1024);
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
static void c6_progress_ui_cb(int percent, const char *status_text)
{
    if (percent < 0)
        percent = 0;
    if (percent > 100)
        percent = 100;
    xSemaphoreTake(fb_mutex, portMAX_DELAY);
    draw_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 0, 385, 1280, 65, 0x0000);
    if (status_text)
        draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, status_text, 140, 392, 52.0f, 0xFFE0);
    uint16_t bar_w = (uint16_t)(percent * 10);
    draw_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 141, 469, bar_w, 80, 0x07E0);
    draw_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 141 + bar_w, 469, 1000 - bar_w, 80, 0x0000);
    char txt_pct[16];
    snprintf(txt_pct, sizeof(txt_pct), "%d%%", percent);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, txt_pct, 595, 475, 70.0f, 0xFFFF);
    flush_screen_vsync();
    memcpy(back_buffer, (void *)fbs[active_fb_idx], LCD_H_RES * LCD_V_RES * 2);
    xSemaphoreGive(fb_mutex);
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void set_c6_fw_menu(void)
{
    char ver_str[48] = {0};
    char header_buf[64] = {0};
    bool is_v3 = false;
    c6_get_fw_version_info(ver_str, sizeof(ver_str), &is_v3);
    snprintf(header_buf, sizeof(header_buf), "C6 FW: %s", ver_str);
    xSemaphoreTake(fb_mutex, portMAX_DELAY);
    safe_clear_screen(back_buffer, 0x0000);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, header_buf, 140, 40, 72.0f, is_v3 ? 0x07E0 : 0xFFE0);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 70, 170, 540, 135, 4, 0x07E0);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "UPGRADE -> 3.1.0", 98, 200, 52.0f, 0x07E0);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 670, 170, 540, 135, 4, 0x07FF);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "DOWNGRADE -> 2.x", 698, 200, 52.0f, 0x07FF);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 390, 620, 500, 120, 4, 0xFFFF);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "DONE", 510, 600, 150.0f, 0xFFFF);
    flush_screen_vsync();
    memcpy(back_buffer, (void *)fbs[active_fb_idx], LCD_H_RES * LCD_V_RES * 2);
    xSemaphoreGive(fb_mutex);
    wait_for_release();
    global_is_touched = false;
    vTaskResume(hTaskHardwareTouchDriver);
    while (1)
    {
        uint16_t tx = global_touchX, ty = global_touchY;
        if (global_is_touched)
        {
            if (tx >= 60 && tx <= 180 && ty >= 390 && ty <= 890)
                break;
            if (tx >= 495 && tx <= 630 && ty >= 70 && ty <= 610)
            {
                vTaskSuspend(hTaskHardwareTouchDriver);
                xSemaphoreTake(fb_mutex, portMAX_DELAY);
                draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 132, 460, 1018, 98, 4, 0xFFFF);
                flush_screen_vsync();
                memcpy(back_buffer, (void *)fbs[active_fb_idx], LCD_H_RES * LCD_V_RES * 2);
                xSemaphoreGive(fb_mutex);
                if (strcmp(ver_str, "3.1.0") == 0)
                    c6_progress_ui_cb(100, "Already 3.1.0!");
                else
                {
                    if (c6_flash_from_embedded_zip("c6_v3.bin", c6_progress_ui_cb))
                    {
                        c6_get_fw_version_info(ver_str, sizeof(ver_str), &is_v3);
                        snprintf(header_buf, sizeof(header_buf), "C6 FW: %s", ver_str);
                        uint16_t hdr_col = 0xFFE0;
                        if (is_v3)
                            hdr_col = 0x07E0;
                        xSemaphoreTake(fb_mutex, portMAX_DELAY);
                        draw_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 0, 25, 1280, 100, 0x0000);
                        draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, header_buf, 140, 40, 72.0f, hdr_col);
                        flush_screen_vsync();
                        memcpy(back_buffer, (void *)fbs[active_fb_idx], LCD_H_RES * LCD_V_RES * 2);
                        xSemaphoreGive(fb_mutex);
                    }
                }
                global_is_touched = false;
                vTaskResume(hTaskHardwareTouchDriver);
                vTaskDelay(pdMS_TO_TICKS(50));
                wait_for_release();
                global_is_touched = false;
            }
            if (tx >= 495 && tx < 630 && ty >= 670 && ty < 1210)
            {
                vTaskSuspend(hTaskHardwareTouchDriver);
                xSemaphoreTake(fb_mutex, portMAX_DELAY);
                draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 132, 460, 1018, 98, 4, 0xFFFF);
                flush_screen_vsync();
                memcpy(back_buffer, (void *)fbs[active_fb_idx], LCD_H_RES * LCD_V_RES * 2);
                xSemaphoreGive(fb_mutex);
                if (!is_v3 && strncmp(ver_str, "UNKNOWN", 7) != 0)
                    c6_progress_ui_cb(100, "Already v2.x!");
                else
                {
                    if (c6_flash_from_embedded_zip("c6_v2.bin", c6_progress_ui_cb))
                    {
                        c6_get_fw_version_info(ver_str, sizeof(ver_str), &is_v3);
                        snprintf(header_buf, sizeof(header_buf), "C6 FW: %s", ver_str);
                        uint16_t hdr_col = 0xFFE0;
                        if (is_v3)
                            hdr_col = 0x07E0;
                        xSemaphoreTake(fb_mutex, portMAX_DELAY);
                        draw_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 0, 25, 1280, 100, 0x0000);
                        draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, header_buf, 140, 40, 72.0f, hdr_col);
                        flush_screen_vsync();
                        memcpy(back_buffer, (void *)fbs[active_fb_idx], LCD_H_RES * LCD_V_RES * 2);
                        xSemaphoreGive(fb_mutex);
                    }
                }
                global_is_touched = false;
                vTaskResume(hTaskHardwareTouchDriver);
                vTaskDelay(pdMS_TO_TICKS(50));
                wait_for_release();
                global_is_touched = false;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    wait_for_release();
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void refresh_menu_self(void)
{
    xSemaphoreTake(fb_mutex, portMAX_DELAY);
    memset(back_buffer, 0x00, 800 * 1280 * 2);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 70, 185, 500, 125, 4, 0x07FF);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "WiFi", 225, 195, 100.0f, 0x07FF);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 710, 185, 500, 125, 4, 0x07FF);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, " OTA!", 830, 195, 100.0f, 0x07FF);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 390, 525, 500, 120, 4, 0xFFE0);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "C6 FW", 485, 520, 130.0f, 0xFFE0);
    flush_screen_vsync();
    memcpy(back_buffer, (void *)fbs[active_fb_idx], LCD_H_RES * LCD_V_RES * 2);
    xSemaphoreGive(fb_mutex);
    wait_for_release();
}
//=====================================================================================================
void set_ntp_and_demo_menu(void)
{

    refresh_menu_self();
    vTaskDelay(pdMS_TO_TICKS(300));
    global_is_touched = false;

    vTaskResume(hTaskHardwareTouchDriver);

    while (1)
    {
        uint16_t tx = global_touchX, ty = global_touchY;

        if (global_is_touched)
        {
            // C6 FW
            if (tx >= 155 && tx <= 275 && ty >= 390 && ty <= 890)
            {
                printf("[MENU NTP] -> Kliknieto C6 FW. Powrot.\n");
                set_c6_fw_menu();
                refresh_menu_self();
                vTaskResume(hTaskHardwareTouchDriver);
            }

            // OTA MENU!
            if (tx >= 490 && tx <= 615 && ty >= 710 && ty <= 1210)
            {
                printf("[MENU NTP] -> Kliknieto OTA!\n");
                set_ota_menu();
                refresh_menu_self();
                vTaskResume(hTaskHardwareTouchDriver);
            }

            // Obsluga przycisku WiFi (wyjscie na dolnym pasku)
            if (tx >= 490 && tx <= 615 && ty >= 70 && ty <= 570)
            {
                start_wifi_portal();

                xSemaphoreTake(fb_mutex, portMAX_DELAY);
                memset(back_buffer, 0x00, 800 * 1280 * 2);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "AP: ESP32-CLOCK-SETUP", 100, 150, 75.0f, 0x07FF);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "URL: http://192.168.4.1", 100, 270, 75.0f, 0x07E0);
                draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 710, 500, 500, 120, 4, 0xF100);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "CANCEL", 790, 495, 110.0f, 0xF100);
                flush_screen_vsync();
                xSemaphoreGive(fb_mutex);
                wait_for_release();
                global_is_touched = false;
                if (hTaskHardwareTouchDriver != NULL)
                {
                    vTaskResume(hTaskHardwareTouchDriver);
                }

                while (is_wifi_portal_active())
                {
                    if (global_is_touched && global_touchX >= 180 && global_touchX <= 300 && global_touchY >= 710 && global_touchY <= 1210)
                    {
                        stop_wifi_portal();
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(30));
                }
                refresh_menu_self();
                vTaskResume(hTaskHardwareTouchDriver);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }

    vTaskSuspend(hTaskHardwareTouchDriver);

    wait_for_release();
    vTaskDelay(pdMS_TO_TICKS(150));
    old_seconds = 111;
    // Upewniamy się, że żaden transfer DMA zlecony w menu nie trwa w tle
    xSemaphoreTake(vsync_sem, pdMS_TO_TICKS(50));
}

//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void set_max_briggtness(void)
{
    set_brightness(100);
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void restore_brightness(void)
{
    uint32_t duty = 1023 * BRIGHTNESS / 100;
    if (duty > 1023)
    {
        duty = 1023;
    }
    ledc_set_duty(BACKLIGHT_LEDC_MODE, BACKLIGHT_LEDC_CHANNEL, duty);
    ledc_update_duty(BACKLIGHT_LEDC_MODE, BACKLIGHT_LEDC_CHANNEL);
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void set_brightness(uint8_t dana)
{
    uint32_t duty = 1023 * dana / 100;
    if (duty > 1023)
    {
        duty = 1023;
    }
    ledc_set_duty(BACKLIGHT_LEDC_MODE, BACKLIGHT_LEDC_CHANNEL, duty);
    ledc_update_duty(BACKLIGHT_LEDC_MODE, BACKLIGHT_LEDC_CHANNEL);
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void flush_screen_vsync(void)
{
    uint8_t next_idx = 1 - active_fb_idx;
    esp_cache_msync((void *)fbs[next_idx], LCD_H_RES * LCD_V_RES * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    lcd.lcd_draw_bitmap(0, 0, LCD_H_RES, LCD_V_RES, (uint8_t *)fbs[next_idx]);
    xSemaphoreTake(vsync_sem, portMAX_DELAY);
    active_fb_idx = next_idx;
    back_buffer = (uint16_t *)fbs[1 - active_fb_idx];
}
//=====================================================================================================
//=====================================================================================================
//=====================================================================================================
void set_ota_menu(void)
{
    char ip_buf[32] = {0}, url_buf[64] = {0};
    bool ota_running = false;
    xSemaphoreTake(fb_mutex, portMAX_DELAY);
    memset(back_buffer, 0x00, 800 * 1280 * 2);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 140, 145, 1000, 135, 4, 0x07E0);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "ROUTER (STA)", 415, 165, 90.0f, 0x07E0);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 140, 320, 1000, 135, 4, 0x07FF);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "AP: 192.168.4.4", 365, 340, 90.0f, 0x07FF);
    draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 390, 600, 500, 120, 4, 0xFFFF);
    draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "DONE", 510, 580, 150.0f, 0xFFFF);
    flush_screen_vsync();
    xSemaphoreGive(fb_mutex);
    wait_for_release();
    global_is_touched = false;
    vTaskResume(hTaskHardwareTouchDriver);
    while (1)
    {
        uint16_t tx = global_touchX, ty = global_touchY;
        if (global_is_touched)
        {
            if (tx >= 80 && tx <= 200 && ty >= 390 && ty <= 890)
                break;
            if (!ota_running && tx >= 520 && tx <= 655 && ty >= 140 && ty <= 1140)
            {
                xSemaphoreTake(fb_mutex, portMAX_DELAY);
                memset(back_buffer, 0x00, 800 * 1280 * 2);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "LACZENIE Z ROUTEREM...", 225, 240, 75.0f, 0xFFE0);
                flush_screen_vsync();
                xSemaphoreGive(fb_mutex);
                bool ok = start_ota_sta_mode(ip_buf, sizeof(ip_buf));
                snprintf(url_buf, sizeof(url_buf), ok ? "http://%s/" : "BLAD POLACZENIA WIFI!", ip_buf);
                xSemaphoreTake(fb_mutex, portMAX_DELAY);
                memset(back_buffer, 0x00, 800 * 1280 * 2);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, url_buf, 150, 240, 80.0f, ok ? 0x07E0 : 0xF800);
                draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 390, 600, 500, 120, 4, 0xFFFF);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "DONE", 510, 580, 150.0f, 0xFFFF);
                flush_screen_vsync();
                xSemaphoreGive(fb_mutex);
                ota_running = ok;
                wait_for_release();
            }
            if (!ota_running && tx >= 345 && tx <= 480 && ty >= 140 && ty <= 1140)
            {
                bool ok = start_ota_ap_mode();
                xSemaphoreTake(fb_mutex, portMAX_DELAY);
                memset(back_buffer, 0x00, 800 * 1280 * 2);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "AP: ESP32-OTA-UPDATE", 100, 150, 75.0f, 0x07FF);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "URL: http://192.168.4.4", 100, 270, 75.0f, 0x07E0);
                draw_hollow_rectangle_90(back_buffer, LCD_H_RES, LCD_V_RES, 390, 600, 500, 120, 4, 0xFFFF);
                draw_text_90(back_buffer, LCD_H_RES, LCD_V_RES, "DONE", 510, 580, 150.0f, 0xFFFF);
                flush_screen_vsync();
                xSemaphoreGive(fb_mutex);
                ota_running = ok;
                wait_for_release();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    if (ota_running)
        stop_ota_mode();
    wait_for_release();
}