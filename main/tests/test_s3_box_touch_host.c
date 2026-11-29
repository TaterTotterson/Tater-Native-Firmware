#include "fake.h"
#include "touch_s3_box.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t address, probing, status, key;
static uint8_t packet[256];
static size_t length;
static bool second_read, fail_read, fail_write;
static unsigned acknowledgements;
i2c_cmd_handle_t i2c_cmd_link_create(void) { return &address; }
void i2c_cmd_link_delete(i2c_cmd_handle_t cmd) { (void)cmd; }
esp_err_t i2c_master_start(i2c_cmd_handle_t cmd) { (void)cmd; return ESP_OK; }
esp_err_t i2c_master_stop(i2c_cmd_handle_t cmd) { (void)cmd; return ESP_OK; }
esp_err_t i2c_master_write_byte(i2c_cmd_handle_t cmd, uint8_t b, bool ack)
{ (void)cmd; assert(ack); probing = b >> 1; return ESP_OK; }
esp_err_t i2c_master_cmd_begin(int port, i2c_cmd_handle_t cmd, unsigned timeout)
{ (void)cmd; assert(port == 0 && timeout > 0); return probing == address ? ESP_OK : ESP_FAIL; }
esp_err_t i2c_master_write_read_device(int port,uint8_t addr,const uint8_t *reg,size_t rn,uint8_t *out,size_t n,unsigned timeout)
{
    (void)port; (void)timeout; assert(addr == address && rn == 2 && n == 1);
    if (fail_read) return ESP_ERR_TIMEOUT;
    uint16_t r = ((uint16_t)reg[0] << 8) | reg[1];
    assert(r == 0x814e || r == 0x814f + (status & 0x0f) * 8);
    *out = r == 0x814e ? status : key; return ESP_OK;
}
esp_err_t i2c_master_write_to_device(int port,uint8_t addr,const uint8_t *data,size_t n,unsigned timeout)
{
    (void)port; (void)timeout; assert(addr == address && n == 3);
    assert(data[0] == 0x81 && data[1] == 0x4e && data[2] == 0);
    if (fail_write) return ESP_ERR_TIMEOUT;
    ++acknowledgements; return ESP_OK;
}
esp_err_t i2c_master_read_from_device(int port,uint8_t addr,uint8_t *out,size_t n,unsigned timeout)
{
    (void)port; (void)timeout; assert(addr == address);
    if (fail_read) return ESP_ERR_TIMEOUT;
    if (!second_read) { assert(n == 2); out[0] = length; out[1] = length >> 8; second_read = length >= 2 && length <= 256; }
    else { assert(n == length); memcpy(out,packet,n); second_read = false; }
    return ESP_OK;
}
static bool read_home(void)
{ bool pressed = false; assert(tater_s3_box_touch_read_home(&pressed) == ESP_OK); return pressed; }
static void tt_packet(size_t n, uint8_t id, uint16_t signal)
{
    length=n; second_read=false; memset(packet,0,sizeof(packet)); packet[0]=n; packet[1]=n>>8;
    packet[2]=id; packet[6]=signal; packet[7]=signal>>8;
}
int main(void)
{
    bool pressed=true;
    assert(tater_s3_box_touch_read_home(&pressed)==ESP_ERR_INVALID_STATE && !pressed);
    assert(tater_s3_box_touch_read_home(NULL)==ESP_ERR_INVALID_ARG);
    address=0; assert(tater_s3_box_touch_init()==ESP_ERR_NOT_FOUND);
    for (unsigned i=0;i<2;i++) {
        address=i ? 0x14 : 0x5d; assert(tater_s3_box_touch_init()==ESP_OK);
        assert(!strcmp(tater_s3_box_touch_controller(),"GT911"));
        status=0; assert(!read_home());
        status=0x90; key=1; assert(read_home());
        status=0; assert(read_home()); /* No fresh report preserves a held key. */
        status=0x91; assert(read_home()); /* A contact plus Home uses the next key byte. */
        status=0x95; assert(read_home()); /* The same rule holds for five contacts. */
        status=0x90; key=2; assert(!read_home()); /* Other key bits cannot key Home. */
        status=0x81; assert(!read_home()); /* LCD coordinates are not Home. */
        status=0x90; key=1; fail_write=true;
        assert(tater_s3_box_touch_read_home(&pressed)==ESP_ERR_TIMEOUT && !pressed);
        fail_write=false; assert(read_home());
        key=0; assert(!read_home());
        status=0x96;
        assert(tater_s3_box_touch_read_home(&pressed)==ESP_ERR_INVALID_RESPONSE && !pressed);
        status=0x90;
        fail_read=true; assert(tater_s3_box_touch_read_home(&pressed)==ESP_ERR_TIMEOUT && !pressed); fail_read=false;
    }
    assert(acknowledgements>0);
    address=0x24; assert(tater_s3_box_touch_init()==ESP_OK);
    assert(!strcmp(tater_s3_box_touch_controller(),"TT21100"));
    length=0; assert(!read_home());
    tt_packet(14,3,1); assert(read_home());
    tt_packet(17,1,0); assert(read_home()); /* A point report cannot change Home. */
    tt_packet(14,3,256); assert(read_home()); /* Keep the full 16-bit signal. */
    tt_packet(14,3,0); assert(!read_home());
    tt_packet(14,1,1); assert(!read_home()); /* Wrong report ID is not a key. */
    length=257; second_read=false;
    assert(tater_s3_box_touch_read_home(&pressed)==ESP_ERR_INVALID_SIZE && !pressed);
    tt_packet(14,3,1); packet[0]=13;
    assert(tater_s3_box_touch_read_home(&pressed)==ESP_ERR_INVALID_RESPONSE && !pressed);
    puts("PASS S3 Home controllers: GT911 addresses/keys, TT21100 button reports, LCD filtering, stale holds, bounds and I2C errors");
}
