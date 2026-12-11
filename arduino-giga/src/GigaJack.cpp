/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaJack.h"
#include "GigaJackRing.h"
#include "GigaJackResample.h"
#include "GigaMemory.h"
#include <mbed.h>
using namespace mg_giga::jack;
extern "C" void DMA1_Stream4_IRQHandler(void);
namespace {
DMA_HandleTypeDef dma;
DAC_HandleTypeDef dac;
TIM_HandleTypeDef tim;
uint32_t *words=nullptr;   // the DMA's ring, in SDRAM (DMA1 cannot reach the M7's TCM)
Ring ring;
Upsampler3 up;
int16_t upOut[3*160];
volatile uint32_t wraps=0,dmaErrors=0;
bool ready=false,running=false,lineMode=false,lineWanted=false;
GigaJackStats stats;
void cleanCache(const uint32_t *p,size_t n) {
    // The DMA reads memory, not the M7's data cache: write the words back.
    uintptr_t a=reinterpret_cast<uintptr_t>(p)&~static_cast<uintptr_t>(31);
    uintptr_t e=(reinterpret_cast<uintptr_t>(p+n)+31u)&~static_cast<uintptr_t>(31);
    SCB_CleanDCache_by_Addr(reinterpret_cast<uint32_t *>(a),static_cast<int32_t>(e-a));
}
// The next word the DMA reads, counted from this stream's start: NDTR within
// the ring and the transfer-complete count (one per ring), read consistently.
// Each stream counts from 0 (hardwareStart): the ring keeps it monotonic
// within a stream (Ring::settle), never across streams.
uint64_t lastRead=0;
uint64_t reader() {
    for(int tries=0;tries<8;++tries) {
        uint32_t w1=wraps;bool tc1=(DMA1->HISR&DMA_HISR_TCIF4)!=0;
        uint32_t left=DMA1_Stream4->NDTR;
        bool tc2=(DMA1->HISR&DMA_HISR_TCIF4)!=0;uint32_t w2=wraps;
        if(w1!=w2 || tc1!=tc2)continue;
        lastRead=(static_cast<uint64_t>(w1)+(tc1?1u:0u))*Words+(left<=Words?Words-left:0u);
        return lastRead;
    }
    return lastRead;
}
uint32_t timerClock() {
    // TIM4 is on APB1 (D2PPRE1). TIMPRE 0: twice PCLK1 unless APB1 is
    // undivided; TIMPRE 1: HCLK for /1 and /2, else four times PCLK1.
    uint32_t pclk=HAL_RCC_GetPCLK1Freq();
    uint32_t div=RCC->D2CFGR&RCC_D2CFGR_D2PPRE1;
    if(RCC->CFGR&RCC_CFGR_TIMPRE)return div==RCC_APB1_DIV1 || div==RCC_APB1_DIV2?HAL_RCC_GetHCLKFreq():4u*pclk;
    return div==RCC_APB1_DIV1?pclk:2u*pclk;
}
// The channels' output stage: buffer off (the safe default for any load) or
// on (line mode). The mode bits only change while a channel is disabled.
bool configureChannels(bool line) {
    __HAL_DAC_DISABLE(&dac,DAC_CHANNEL_1);__HAL_DAC_DISABLE(&dac,DAC_CHANNEL_2);
    DAC_ChannelConfTypeDef c={};
    c.DAC_SampleAndHold=DAC_SAMPLEANDHOLD_DISABLE;c.DAC_Trigger=DAC_TRIGGER_T4_TRGO;
    c.DAC_OutputBuffer=line?DAC_OUTPUTBUFFER_ENABLE:DAC_OUTPUTBUFFER_DISABLE;
    c.DAC_ConnectOnChipPeripheral=DAC_CHIPCONNECT_DISABLE;c.DAC_UserTrimming=DAC_TRIMMING_FACTORY;
    if(HAL_DAC_ConfigChannel(&dac,&c,DAC_CHANNEL_1)!=HAL_OK || HAL_DAC_ConfigChannel(&dac,&c,DAC_CHANNEL_2)!=HAL_OK)return false;
    DAC1->DHR12RD=0;   // 0 V until a stream ramps up
    __HAL_DAC_ENABLE(&dac,DAC_CHANNEL_1);__HAL_DAC_ENABLE(&dac,DAC_CHANNEL_2);
    lineMode=line;stats.line=line;return true;
}
bool jackInit() {
    if(ready)return true;
    void *mem=giga_alloc(Words*sizeof(uint32_t)+32u);
    if(!mem)return false;
    words=reinterpret_cast<uint32_t *>((reinterpret_cast<uintptr_t>(mem)+31u)&~static_cast<uintptr_t>(31));
    ring.bind(words,cleanCache);
    __HAL_RCC_GPIOA_CLK_ENABLE();
    GPIO_InitTypeDef g={};g.Pin=GPIO_PIN_4|GPIO_PIN_5;g.Mode=GPIO_MODE_ANALOG;g.Pull=GPIO_NOPULL;
    HAL_GPIO_Init(GPIOA,&g);
    __HAL_RCC_DAC12_CLK_ENABLE();
    dac.Instance=DAC1;
    if(HAL_DAC_Init(&dac)!=HAL_OK)return false;
    if(!configureChannels(false))return false;
    __HAL_RCC_DMA1_CLK_ENABLE();
    dma.Instance=DMA1_Stream4;dma.Init.Request=DMA_REQUEST_DAC1_CH1;dma.Init.Direction=DMA_MEMORY_TO_PERIPH;
    dma.Init.PeriphInc=DMA_PINC_DISABLE;dma.Init.MemInc=DMA_MINC_ENABLE;
    dma.Init.PeriphDataAlignment=DMA_PDATAALIGN_WORD;dma.Init.MemDataAlignment=DMA_MDATAALIGN_WORD;
    dma.Init.Mode=DMA_CIRCULAR;dma.Init.Priority=DMA_PRIORITY_MEDIUM;dma.Init.FIFOMode=DMA_FIFOMODE_DISABLE;
    if(HAL_DMA_Init(&dma)!=HAL_OK)return false;
    NVIC_SetVector(DMA1_Stream4_IRQn,reinterpret_cast<uint32_t>(&DMA1_Stream4_IRQHandler));
    HAL_NVIC_SetPriority(DMA1_Stream4_IRQn,5,0);HAL_NVIC_EnableIRQ(DMA1_Stream4_IRQn);
    __HAL_RCC_TIM4_CLK_ENABLE();
    tim.Instance=TIM4;tim.Init.Prescaler=0;tim.Init.CounterMode=TIM_COUNTERMODE_UP;
    tim.Init.Period=timerClock()/kGigaJackDacRate-1u;tim.Init.ClockDivision=TIM_CLOCKDIVISION_DIV1;
    tim.Init.AutoReloadPreload=TIM_AUTORELOAD_PRELOAD_ENABLE;tim.Init.RepetitionCounter=0;
    if(tim.Init.Period>0xffffu || HAL_TIM_Base_Init(&tim)!=HAL_OK)return false;
    TIM_MasterConfigTypeDef m={};m.MasterOutputTrigger=TIM_TRGO_UPDATE;m.MasterSlaveMode=TIM_MASTERSLAVEMODE_DISABLE;
    if(HAL_TIMEx_MasterConfigSynchronization(&tim,&m)!=HAL_OK)return false;
    ready=true;stats.ready=true;return true;
}
// The stream stops first, while the timer still requests, so the DMA can
// finish the word it holds; every wait is bounded (this runs above the main
// loop's priority: a spin here would freeze the board).
bool waitStreamOff() {
    for(int i=0;i<200000;++i)if(!(DMA1_Stream4->CR&DMA_SxCR_EN))return true;
    ++stats.dma_errors;return false;
}
void hardwareStop() {
    DMA1_Stream4->CR&=~(DMA_SxCR_EN|DMA_SxCR_HTIE|DMA_SxCR_TCIE|DMA_SxCR_TEIE|DMA_SxCR_DMEIE);
    (void)waitStreamOff();
    CLEAR_BIT(DAC1->CR,DAC_CR_DMAEN1);
    HAL_TIM_Base_Stop(&tim);
    DMA1->HIFCR=DMA_HIFCR_CTCIF4|DMA_HIFCR_CHTIF4|DMA_HIFCR_CTEIF4|DMA_HIFCR_CDMEIF4|DMA_HIFCR_CFEIF4;
}
void hardwareStart() {
    ring.start();up.reset();
    wraps=0;lastRead=0;
    DMA_Stream_TypeDef *s=DMA1_Stream4;
    s->CR&=~DMA_SxCR_EN;
    (void)waitStreamOff();
    DMA1->HIFCR=DMA_HIFCR_CTCIF4|DMA_HIFCR_CHTIF4|DMA_HIFCR_CTEIF4|DMA_HIFCR_CDMEIF4|DMA_HIFCR_CFEIF4;
    s->PAR=reinterpret_cast<uint32_t>(&DAC1->DHR12RD);s->M0AR=reinterpret_cast<uint32_t>(words);s->NDTR=Words;
    s->CR|=DMA_SxCR_HTIE|DMA_SxCR_TCIE|DMA_SxCR_TEIE|DMA_SxCR_DMEIE;
    s->CR|=DMA_SxCR_EN;
    DAC1->SR=DAC_SR_DMAUDR1|DAC_SR_DMAUDR2;   // write 1 to clear a past underrun
    SET_BIT(DAC1->CR,DAC_CR_DMAEN1);          // one request per trigger, for both channels' word
    __HAL_TIM_SET_COUNTER(&tim,0);
    HAL_TIM_Base_Start(&tim);
}
// A DMA error or a DAC DMA underrun stops the transfers: start over (a ramp).
void healthCheck() {
    if(!running)return;
    bool stopped=!(DMA1_Stream4->CR&DMA_SxCR_EN),underrun=(DAC1->SR&DAC_SR_DMAUDR1)!=0;
    if(!stopped && !underrun && !dmaErrors)return;
    if(dmaErrors) {stats.dma_errors+=dmaErrors;dmaErrors=0;}
    ++stats.restarts;hardwareStop();hardwareStart();
}
}
// Half played: back to silence at once (GigaJackRing.h); a whole ring: one more wrap.
extern "C" void DMA1_Stream4_IRQHandler(void) {
    uint32_t f=DMA1->HISR;
    if(f&DMA_HISR_HTIF4) {DMA1->HIFCR=DMA_HIFCR_CHTIF4;ring.dma_half_done(0);}
    if(f&DMA_HISR_TCIF4) {DMA1->HIFCR=DMA_HIFCR_CTCIF4;wraps=wraps+1u;ring.dma_half_done(1);}
    if(f&(DMA_HISR_TEIF4|DMA_HISR_DMEIF4)) {DMA1->HIFCR=DMA_HIFCR_CTEIF4|DMA_HIFCR_CDMEIF4;dmaErrors=dmaErrors+1u;}
    if(f&DMA_HISR_FEIF4)DMA1->HIFCR=DMA_HIFCR_CFEIF4;
}
bool giga_jack_start() {
    if(running)return true;
    if(!jackInit())return false;
    if(lineWanted!=lineMode && !configureChannels(lineWanted))return false;
    hardwareStart();running=true;++stats.starts;return true;
}
void giga_jack_set_line(bool on) {lineWanted=on;}
bool giga_jack_line() {return lineWanted;}
void giga_jack_stop() {
    if(!running)return;
    uint64_t r=reader(),zero=ring.ramp_down(r);
    // Until the DMA has played the ramp (24 ms from now).
    for(int i=0;i<40 && reader()<zero+Margin;++i)rtos::ThisThread::sleep_for(std::chrono::milliseconds(2));
    hardwareStop();DAC1->DHR12RD=0;running=false;
}
bool giga_jack_running() {return running;}
size_t giga_jack_room() {
    if(!running)return 0;
    healthCheck();
    return ring.room(reader())/3u;
}
// pcm NULL: silence through the filter, so the voice's last samples decay.
static void upWrite(const int16_t *pcm,size_t n,int32_t gain_q12) {
    while(n) {
        size_t k=n<160?n:160;
        up.run(pcm,k,upOut);
        size_t w=ring.write(reader(),upOut,3*k,gain_q12);
        if(w<3*k)return;   // the caller writes no more than giga_jack_room()
        if(pcm)pcm+=k;
        n-=k;
    }
}
void giga_jack_write(const int16_t *pcm,size_t n,int32_t gain_q12) {if(running)upWrite(pcm,n,gain_q12);}
void giga_jack_silence(size_t n) {if(running)upWrite(nullptr,n,4096);}
void giga_jack_flush_ahead() {if(running) {ring.flush_ahead(reader());up.reset();}}
void giga_jack_stats(GigaJackStats &out) {
    out=stats;out.running=running;out.underruns=ring.behind();out.written=ring.written();
}
