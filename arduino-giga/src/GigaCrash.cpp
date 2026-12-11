/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaCrash.h"
#include "GigaSerialLog.h"
#include <mbed.h>
#include <string.h>
namespace {
struct Record {
    uint32_t magic,count,status,address,value,thread,entry,stack_size,stack_mem,sp,pc,lr,fault_sp,uptime_ms,spare,check;
};
static_assert(sizeof(Record)==64,"two cache lines");
constexpr uint32_t Magic=0x4d474352u;   // "MGCR"
volatile bool rebootArmed=false;
Record last{};bool haveLast=false;
// mbed_die()'s working copies: static, off the 1 KB exception stack it may run on.
mbed_error_ctx dieCtx;Record dieOld,dieNew;
Record *slot() {return reinterpret_cast<Record *>(D3_BKPSRAM_BASE);}
uint32_t checksum(const Record &r) {
    const uint32_t *w=reinterpret_cast<const uint32_t *>(&r);uint32_t s=2166136261u;
    for(size_t i=0;i<sizeof(r)/4-1;++i)s=(s^w[i])*16777619u;
    return s;
}
// The backup SRAM: its clock, and write access to the backup domain.
void backupOpen() {
    RCC->AHB4ENR|=RCC_AHB4ENR_BKPRAMEN;(void)RCC->AHB4ENR;
    PWR->CR1|=PWR_CR1_DBP;
    for(int i=0;i<100000 && !(PWR->CR1&PWR_CR1_DBP);++i) {}
}
bool ramAddress(uint32_t a) {return (a>=0x20000000u && a<0x20020000u) || (a>=0x24000000u && a<0x24080000u) ||
                                    (a>=0x30000000u && a<0x30048000u) || (a>=0x60000000u && a<0x60800000u);}
}
void giga_crash_boot() {
    backupOpen();
    SCB_InvalidateDCache_by_Addr(reinterpret_cast<uint32_t *>(slot()),sizeof(Record));
    Record r;memcpy(&r,slot(),sizeof(r));
    if(r.magic==Magic && r.check==checksum(r)) {last=r;haveLast=true;}
}
void giga_crash_arm_reboot() {rebootArmed=true;}
void giga_crash_print() {
    if(!haveLast) {giga_log().println("MG_GIGA LASTCRASH none=1");return;}
    giga_log().print("MG_GIGA LASTCRASH count=");giga_log().print(last.count);
    giga_log().print(" status=0x");giga_log().print(last.status,HEX);
    giga_log().print(" address=0x");giga_log().print(last.address,HEX);
    giga_log().print(" value=0x");giga_log().print(last.value,HEX);
    giga_log().print(" thread=0x");giga_log().print(last.thread,HEX);
    giga_log().print(" entry=0x");giga_log().print(last.entry,HEX);
    giga_log().print(" stack_size=");giga_log().print(last.stack_size);
    giga_log().print(" stack_mem=0x");giga_log().print(last.stack_mem,HEX);
    giga_log().print(" sp=0x");giga_log().print(last.sp,HEX);
    giga_log().print(" pc=0x");giga_log().print(last.pc,HEX);
    giga_log().print(" lr=0x");giga_log().print(last.lr,HEX);
    giga_log().print(" fault_sp=0x");giga_log().print(last.fault_sp,HEX);
    giga_log().print(" uptime_ms=");giga_log().println(last.uptime_ms);
}
// Mbed's weak mbed_die(): after a fatal error's report (mbed_error), with
// interrupts possibly on. Nothing here allocates, locks or waits on the RTOS.
extern "C" MBED_NORETURN void mbed_die(void) {
    __disable_irq();
    mbed_error_ctx &ctx=dieCtx;memset(&ctx,0,sizeof(ctx));
    (void)mbed_get_last_error_info(&ctx);
    backupOpen();
    Record &old=dieOld;memcpy(&old,slot(),sizeof(old));
    Record &r=dieNew;memset(&r,0,sizeof(r));
    r.magic=Magic;r.count=(old.magic==Magic && old.check==checksum(old))?old.count+1u:1u;
    r.status=static_cast<uint32_t>(ctx.error_status);r.address=ctx.error_address;r.value=ctx.error_value;
    r.thread=ctx.thread_id;r.entry=ctx.thread_entry_address;r.stack_size=ctx.thread_stack_size;
    r.stack_mem=ctx.thread_stack_mem;r.sp=ctx.thread_current_sp;
    int code=MBED_GET_ERROR_CODE(ctx.error_status);
    if((code==MBED_ERROR_CODE_HARDFAULT_EXCEPTION || code==MBED_ERROR_CODE_MEMMANAGE_EXCEPTION ||
        code==MBED_ERROR_CODE_BUSFAULT_EXCEPTION || code==MBED_ERROR_CODE_USAGEFAULT_EXCEPTION) && ramAddress(ctx.error_value)) {
        // The fault context (mbed_fault_context_t): R0-R12, SP, LR, PC, ...
        const volatile uint32_t *fc=reinterpret_cast<const volatile uint32_t *>(ctx.error_value);
        r.fault_sp=fc[13];r.lr=fc[14];r.pc=fc[15];
    }
    r.uptime_ms=osKernelGetTickCount();   // the RTOS tick (1 ms): no 71-minute wrap
    r.check=checksum(r);
    memcpy(slot(),&r,sizeof(r));
    SCB_CleanDCache_by_Addr(reinterpret_cast<uint32_t *>(slot()),sizeof(Record));
    __DSB();
    if(rebootArmed)NVIC_SystemReset();
    // A crash in the first 30 s: Mbed's own signal, the red LED, 4 short, 4 long.
    gpio_t led;gpio_init_out(&led,LED1);
    for(;;) {
        for(int i=0;i<4;++i) {gpio_write(&led,1);wait_us(150000);gpio_write(&led,0);wait_us(150000);}
        for(int i=0;i<4;++i) {gpio_write(&led,1);wait_us(400000);gpio_write(&led,0);wait_us(400000);}
    }
}
