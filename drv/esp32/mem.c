// The memory on the ESP32: drv/drv.h over heap_caps, FreeRTOS, the
// linker symbols of the static data, and the image in flash.
// From main/main.c of the Lua version (`_esp.meminfo`; removed,
// pgvalle-research/atmos-esp32).

#include "esp_cpu.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "drv.h"

// the static RAM (sections.ld.in of esp_system)
extern char _data_start, _data_end, _bss_start, _bss_end;

// the flash does not change while running: read it once (reading the
// image checks its segments, which takes a while)
static bool    FLASH_DONE = false;
static int64_t FLASH_APP, FLASH_PART, FLASH_CHIP;

static void flash_info (void) {
    const esp_partition_t* p = esp_ota_get_running_partition();
    FLASH_PART = p ? p->size : 0;
    FLASH_APP  = 0;
    if (p) {
        esp_partition_pos_t pos = { .offset=p->address, .size=p->size };
        esp_image_metadata_t md;
        if (esp_image_get_metadata(&pos, &md) == ESP_OK) {
            FLASH_APP = md.image_len;
        }
    }
    uint32_t chip = 0;
    if (esp_flash_get_size(NULL, &chip) != ESP_OK) {
        chip = 0;
    }
    FLASH_CHIP = chip;
    FLASH_DONE = true;
}

void drv_meminfo (drv_meminfo_t* m) {
    m->heap_total            = heap_caps_get_total_size(MALLOC_CAP_8BIT);
    m->heap_free             = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    m->heap_min_free         = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
    m->heap_largest_free     = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    m->internal_total        = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    m->internal_free         = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    m->internal_min_free     = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    m->internal_largest_free = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    m->stack_free            = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);

    // the program runs in app_main (drv/esp32/main.c), the main task;
    // the stack grows down from its start + size
    m->stack_total = CONFIG_ESP_MAIN_TASK_STACK_SIZE;
    char* lo = (char*) xTaskGetStackStart(NULL);
    char* sp = (char*) esp_cpu_get_sp();
    m->stack_used  = (lo + m->stack_total) - sp;
    m->stack_peak  = m->stack_total - m->stack_free;

    m->static_ram  = (&_data_end - &_data_start) + (&_bss_end - &_bss_start);

    if (!FLASH_DONE) {
        flash_info();
    }
    m->flash_app       = FLASH_APP;
    m->flash_partition = FLASH_PART;
    m->flash_chip      = FLASH_CHIP;
}
