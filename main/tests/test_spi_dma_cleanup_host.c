#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPI_MASTER_ISR_ATTR
#define ESP_OK 0
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define SPI_TRANS_USE_RXDATA 1U
#define SPI_TRANS_USE_TXDATA 2U
typedef int esp_err_t;
typedef struct {
    uint32_t flags, length, rxlength;
    const void *tx_buffer;
    void *rx_buffer;
    uint8_t tx_data[4], rx_data[4];
} spi_transaction_t;
typedef struct {
    spi_transaction_t *trans;
    uint32_t *buffer_to_send, *buffer_to_rcv;
} spi_trans_priv_t;
typedef struct { bool dma_enabled; } spi_bus_attr_t;
typedef struct { const spi_bus_attr_t *bus_attr; } spi_host_t;

#define DMA_ATTR __attribute__((aligned(4)))
#define SAT1_XMOS_FLASH_PAGE_SIZE 256
/* ACTUAL_SAT1_DMA_BUFFERS */

static void *owned[4];
static unsigned live, calls, fail_call, sync_fail_call, borrow_mask;
static void tracked_free(void *p)
{
    if (!p) return;
    unsigned i;
    for (i = 0; i < 4 && owned[i] != p; ++i) {}
    assert(i < 4); /* Never free a borrowed application or inline buffer. */
    owned[i] = NULL;
    assert(live > 0); --live;
    free(p);
}
static esp_err_t setup_dma_priv_buffer(spi_host_t *host, uint32_t *buffer,
        uint32_t len, bool is_tx, uint32_t flags, uint32_t **ret_buffer)
{
    (void)host; (void)flags;
    ++calls;
    if (calls == fail_call) return ESP_ERR_NO_MEM;
    if (borrow_mask & (1U << (calls - 1))) {
        *ret_buffer = buffer;
        return calls == sync_fail_call ? ESP_ERR_INVALID_ARG : ESP_OK;
    }
    /* Match the SDK's word-aligned bounce allocation/copy. */
    len = (len + 3) & ~3U;
    void *p = malloc(len);
    assert(p);
    unsigned i;
    for (i = 0; i < 4 && owned[i]; ++i) {}
    assert(i < 4); owned[i] = p; ++live;
    if (is_tx) memcpy(p, buffer, len);
    else memset(p, 0x5a, len);
    *ret_buffer = p;
    return calls == sync_fail_call ? ESP_ERR_INVALID_ARG : ESP_OK;
}
#define free tracked_free
/* ACTUAL_UNINSTALL */
/* ACTUAL_SETUP */
#undef free

static void scenario(uint32_t flags, bool dma, bool tx, bool rx,
        unsigned allocation_failure, unsigned sync_failure)
{
    uint32_t tx_data = 0x11111111, rx_data = 0x22222222;
    spi_transaction_t t = {.flags=flags, .length=32, .rxlength=32,
        .tx_buffer=tx ? &tx_data : NULL, .rx_buffer=rx ? &rx_data : NULL};
    memset(t.tx_data, 0x11, sizeof(t.tx_data));
    memset(t.rx_data, 0x22, sizeof(t.rx_data));
    spi_bus_attr_t attr = {.dma_enabled=dma};
    spi_host_t host = {.bus_attr=&attr};
    spi_trans_priv_t priv = {.trans=&t};
    calls=0; fail_call=allocation_failure; sync_fail_call=sync_failure;
    assert(live == 0);
    esp_err_t err = setup_priv_desc(&host, &priv);
    if (allocation_failure || sync_failure) {
        assert(err == (allocation_failure ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_ARG));
        assert(live == 0 && !priv.buffer_to_send && !priv.buffer_to_rcv);
        assert(rx_data == 0x22222222 && t.rx_data[0] == 0x22);
        uninstall_priv_desc(&priv); /* Empty cleanup must also be safe. */
    } else {
        assert(err == ESP_OK);
        uninstall_priv_desc(&priv);
        if (dma && (rx || (flags & SPI_TRANS_USE_RXDATA)))
            assert((flags & SPI_TRANS_USE_RXDATA) ? t.rx_data[0] == 0x5a : rx_data == 0x5a5a5a5a);
        if (!dma) assert(calls == 0 && rx_data == 0x22222222);
    }
    assert(live == 0);
}
static void maximum_sat1_transfer(void)
{
    memset(s_spi_tx_buffer, 0x11, sizeof(s_spi_tx_buffer));
    memset(s_spi_rx_buffer, 0x22, sizeof(s_spi_rx_buffer));
    spi_transaction_t t = {.length=SAT1_SPI_MAX_TRANSFER_BYTES*8,
        .rxlength=SAT1_SPI_MAX_TRANSFER_BYTES*8,
        .tx_buffer=s_spi_tx_buffer, .rx_buffer=s_spi_rx_buffer};
    spi_bus_attr_t attr = {.dma_enabled=true};
    spi_host_t host = {.bus_attr=&attr};
    spi_trans_priv_t priv = {.trans=&t};
    calls=0; fail_call=0; sync_fail_call=0;
    assert(setup_priv_desc(&host, &priv) == ESP_OK);
    uninstall_priv_desc(&priv);
    assert(live == 0);
    for (unsigned i = 0; i < SAT1_SPI_MAX_TRANSFER_BYTES; ++i)
        assert(s_spi_rx_buffer[i] == 0x5a);
    for (unsigned i = SAT1_SPI_MAX_TRANSFER_BYTES; i < sizeof(s_spi_rx_buffer); ++i)
        assert(s_spi_rx_buffer[i] == 0x22);
}
int main(void)
{
    for (unsigned inline_data = 0; inline_data < 2; ++inline_data) {
        uint32_t flags = inline_data ? SPI_TRANS_USE_RXDATA | SPI_TRANS_USE_TXDATA : 0;
        scenario(flags, true, true, true, 0, 0);
        scenario(flags, true, true, true, 1, 0);
        scenario(flags, true, true, true, 2, 0);
        scenario(flags, true, true, true, 0, 1);
        scenario(flags, true, true, true, 0, 2);
        scenario(flags, false, true, true, 0, 0);
    }
    scenario(0, true, true, false, 1, 0);
    scenario(0, true, false, true, 1, 0);
    scenario(0, true, true, false, 0, 0);
    scenario(0, true, false, true, 0, 0);
    /* DMA-capable originals may be borrowed even when another buffer fails. */
    borrow_mask = 1;
    scenario(0, true, true, true, 2, 0);
    scenario(0, true, true, true, 0, 1);
    scenario(0, true, true, true, 0, 2);
    borrow_mask = 2;
    scenario(0, true, true, true, 0, 2);
    borrow_mask = 3;
    scenario(0, true, true, true, 0, 2);
    borrow_mask = 0;
    maximum_sat1_transfer();
    puts("PASS actual SDK SPI cleanup and SAT1 DMA bounds: allocation/sync failures, borrowed/inline buffers, normal receive, DMA disabled, maximum flash command padding");
    return 0;
}
