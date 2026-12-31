#!/usr/bin/env python3
"""Compile the actual Goodix protocol and runtime sections with a fake SPI bus."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "drivers/board/ft3683g.c").read_text()
protocol = src.split("/* ---- Garnet Goodix Berlin-D", 1)[1]
protocol = "/* ---- Garnet Goodix Berlin-D" + protocol.split("/* ---- end of host-testable", 1)[0]
runtime = src.split("/* Goodix runtime shares", 1)[1]
runtime = "/* Goodix runtime shares" + runtime.split("/* ---- bring-up & thread", 1)[0]
contacts = src.split("#define FOCALTECH_EVENT_DOWN", 1)[1]
contacts = "#define FOCALTECH_EVENT_DOWN" + contacts.split("static void\nrelease_all", 1)[0]
harness = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#define FT_GPI_BUF_MAX 1024u
#define FOCALTECH_MAX_TOUCHES 10u
#define HAKIOS_TOUCH_DOWN 1
#define HAKIOS_TOUCH_MOVE 2
#define HAKIOS_TOUCH_UP 3
static bool goodix_mode;
static bool (*spi_transfer)(const uint8_t *, uint8_t *, uint32_t);
static struct { uint32_t max_x, max_y; } wired = {1220, 2712};
#define WIRED (&wired)
static uint64_t ticks;
static uint64_t now_us(void) { return ticks; }
static void ft_sleep_ms(uint32_t ms) { ticks += ms * 1000; }
static unsigned fts_calls;
static bool focaltech_probe(void) { fts_calls++; return true; }
static unsigned events[4], last_id, last_x, last_y;
static void hakios_touch_post(unsigned event, unsigned id, unsigned x, unsigned y)
{ events[event]++; last_id = id; last_x = x; last_y = y; }
"""
tests = r"""
static uint8_t version[28], info[256], report[GARNET_GDX_REPORT_SIZE];
static uint32_t info_len, acks, reads, expected_addr = 0x10350;
static bool fail_ack;
static void put16(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { put16(p,v); put16(p+2,v>>16); }
static void seal(uint8_t *p, uint32_t n) {
    unsigned sum=0;
    for (unsigned i=0;i<n-2;i++) sum += p[i];
    put16(p+n-2, sum);
}
static bool fake_spi(const uint8_t *tx, uint8_t *rx, uint32_t len) {
    assert(len >= 6 && len <= FT_GPI_BUF_MAX);
    uint32_t addr = ((uint32_t)tx[1]<<24)|((uint32_t)tx[2]<<16)|((uint32_t)tx[3]<<8)|tx[4];
    if (tx[0] == 0xf0) {
        assert(addr == expected_addr && len == 6 && tx[5] == 0 && !rx);
        if (fail_ack) return false;
        acks++;
        return true;
    }
    assert(tx[0] == 0xf1 && rx && len >= 9);
    assert(tx[5] == 0xff && tx[6] == 0xff && tx[7] == 0xff);
    const uint8_t *data;
    uint32_t size;
    if (addr == GARNET_GDX_VERSION) { data=version; size=sizeof(version); }
    else if (addr == GARNET_GDX_IC_INFO) { data=info; size=info_len; }
    else { assert(addr == expected_addr); data=report; size=sizeof(report); }
    assert(len-8 <= size);
    for (unsigned i=8;i<len;i++) assert(tx[i] == 0);
    memset(rx,0,len);
    memcpy(rx+8,data,len-8);
    reads++;
    return true;
}
static void v1(void) {
    memset(info,0,sizeof(info));
    info_len=181; // parameter lists end at byte 37; misc+other 142; checksum 2.
    put16(info,info_len); info[3]=1;
    put32(info+37+44,expected_addr);
    put16(info+37+48,8); put16(info+37+50,8);
    put16(info+37+138,1220); put16(info+37+140,2712);
    seal(info,info_len);
}
static void v2(void) {
    memset(info,0,sizeof(info));
    info[3]=2;
    put32(info+12, (160u<<20)|24u);
    put32(info+12+4+7, expected_addr);
    put16(info+12+4+11,8); put16(info+12+4+13,8);
    put32(info+36, (230u<<20)|18u);
    put16(info+36+4+10,1220); put16(info+36+4+12,2712);
    info_len=56; put16(info,info_len); seal(info,info_len);
}
static void make_report(unsigned n, unsigned x, unsigned y) {
    memset(report,0,sizeof(report));
    report[0]=0x80; report[2]=n;
    for (unsigned i=0; i<n && i<10; i++) {
        uint8_t *p=report+8+8*i;
        p[0]=(i<<4)|2; put16(p+2,x+i); put16(p+4,y+i);
    }
    seal(report,8);
    if(n && n<=10) seal(report+8,n*8+2);
}
int main(void) {
    struct garnet_gdx_info parsed;
    spi_transfer=fake_spi;
    memcpy(version,"9916S",5); version[23]=3; seal(version,sizeof(version));
    assert(!gdx_read(1,report,0));
    assert(!gdx_read(1,report,GARNET_GDX_MAX_READ+1));
    goodix_mode=false; assert(selected_touch_probe()); assert(fts_calls==1);
    goodix_mode=true;
    v1(); assert(gdx_parse_info(info,info_len,&parsed));
    assert(parsed.touch_addr==expected_addr && parsed.max_x==1220 && parsed.max_y==2712);
    info[3]^=1; assert(!gdx_parse_info(info,info_len,&parsed)); v1();
    info[32]=255; seal(info,info_len); assert(!gdx_parse_info(info,info_len,&parsed)); v1();
    put16(info+37+50,6); seal(info,info_len); assert(!gdx_parse_info(info,info_len,&parsed)); v1();
    assert(selected_touch_probe());
    v2(); assert(selected_touch_probe());
    assert(gdx_touch_addr==expected_addr && gdx_max_x==1220 && gdx_max_y==2712);
    assert(fts_calls==1 && acks==0);
    info[12]=0; seal(info,info_len); assert(!gdx_parse_info(info,info_len,&parsed)); v2();
    info[12]=255; seal(info,info_len); assert(!gdx_parse_info(info,info_len,&parsed)); v2();
    uint32_t n; bool frame;
    make_report(1,0,0);
    assert(gdx_parse_report(report,sizeof(report),&n) && n==1);
    assert(gdx_poll(&n,&frame) && frame && events[1]==1 && last_x==0 && last_y==0);
    make_report(1,1219,2711);
    assert(gdx_poll(&n,&frame) && frame && events[2]==1 && last_x==65535 && last_y==65535);
    make_report(2,100,200);
    assert(gdx_poll(&n,&frame) && frame && events[1]==2 && last_id==1);
    make_report(0,0,0);
    assert(gdx_poll(&n,&frame) && frame && events[3]==2);
    make_report(1,50,50); fail_ack=true;
    assert(!gdx_poll(&n,&frame) && !frame && events[1]==2); fail_ack=false;
    report[6]^=1; unsigned old_acks=acks;
    assert(!gdx_poll(&n,&frame) && acks==old_acks);
    make_report(1,20,20); report[8+2]^=1;
    assert(!gdx_poll(&n,&frame) && events[1]==2);
    make_report(11,0,0); assert(!gdx_parse_report(report,sizeof(report),&n));
    make_report(2,0,0); report[16]=2; seal(report+8,18);
    assert(!gdx_parse_report(report,sizeof(report),&n));
    make_report(10,0,0); assert(gdx_parse_report(report,sizeof(report),&n) && n==10);
    assert(!gdx_parse_report(report,8,&n));
    make_report(1,20,20); assert(gdx_poll(&n,&frame) && frame);
    memset(report,0,sizeof(report)); ticks+=250001;
    assert(gdx_poll(&n,&frame) && !frame && events[3]==3);
    memset(report,0,sizeof(report)); report[0]=0x40; report[2]=1; seal(report,8);
    assert(gdx_poll(&n,&frame) && !frame);
    puts("PASS: v1/v2 IC info, bounds, SPI frames, no FTS fallback, multi-touch, ACK failure, checksum, release and request handling");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    c = Path(d) / "test.c"
    exe = Path(d) / "test"
    c.write_text(harness + protocol + contacts + runtime + tests)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                    "-Werror", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

# The first handset test stopped before SPI because RT_STS read low on an
# output-only PMIC GPIO. Compile the actual VDDIO function against fake SPMI.
power = src.split("/* ---- Goodix VDDIO host-testable ----", 1)[1]
power = "/* ---- Goodix VDDIO host-testable ----" + power.split("/* ---- end of Goodix VDDIO host-testable", 1)[0]
power_harness = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
typedef uintptr_t vm_offset_t;
static uint8_t regs[256];
static unsigned writes, fail_reg, ignored_reg, config_reads;
static bool locked, fail_status, fail_readback;
static void hakios_spmi_lock(void) { assert(!locked); locked=true; }
static void hakios_spmi_unlock(void) { assert(locked); locked=false; }
static void ft_sleep_ms(unsigned ms) { assert(!locked && ms==10); }
static const char *hakios_spmi_read(vm_offset_t ch, uint8_t reg, uint8_t *p, uint32_t n) {
    assert(locked && ch==2);
    if (reg==0x40 && ++config_reads==2 && fail_readback) return "read error";
    if (reg==0x10 && fail_status) return "status error";
    memcpy(p,regs+reg,n); return NULL;
}
static const char *hakios_spmi_write(vm_offset_t ch, uint8_t reg, uint8_t val) {
    assert(locked && ch==1 && reg!=0x41);
    writes++;
    if (reg==fail_reg) return "denied";
    if (reg!=ignored_reg) regs[reg]=val;
    return NULL;
}
static void reset(uint8_t subtype) {
    memset(regs,0,sizeof(regs));
    regs[4]=0x10; regs[5]=subtype; regs[0x41]=1;
    writes=fail_reg=ignored_reg=config_reads=0; fail_status=fail_readback=false;
}
"""
power_tests = r"""
int main(void) {
    reset(0x10);
    assert(goodix_enable_vddio(1,2) && writes==5);
    assert(regs[0x40]==1 && regs[0x44]==0x80 && regs[0x41]==1 && regs[0x10]==0);
    writes=0; config_reads=0; fail_status=true;
    assert(goodix_enable_vddio(1,2) && writes==0);
    reset(0x09);
    assert(goodix_enable_vddio(1,2) && writes==4);
    assert(regs[0x40]==0x11 && regs[0x44]==0 && regs[0x41]==1);
    reset(0x15); fail_reg=0x44;
    assert(!goodix_enable_vddio(1,2) && regs[0x46]==0);
    reset(0x11); ignored_reg=0x44;
    assert(!goodix_enable_vddio(1,2));
    reset(0x10); fail_readback=true;
    assert(!goodix_enable_vddio(1,2));
    reset(0xff); assert(!goodix_enable_vddio(1,2) && writes==0);
    reset(0x10); regs[4]=0; assert(!goodix_enable_vddio(1,2) && writes==0);
    puts("PASS: PMIC GPIO output readback, both subtype layouts, VIN preservation, denied writes, readback mismatch, unsupported GPIO");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as d:
    c = Path(d) / "power.c"
    exe = Path(d) / "power"
    c.write_text(power_harness + power + power_tests)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                    "-Werror", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
