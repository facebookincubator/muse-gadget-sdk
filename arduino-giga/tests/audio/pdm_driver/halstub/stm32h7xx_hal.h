/* Host stub of the STM32H7 HAL surface audio.c uses (review harness only).
 * Records calls so tests can prove ordering and NULL-safety. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { HAL_OK = 0, HAL_ERROR = 1 } HAL_StatusTypeDef;
typedef int IRQn_Type;
#define DMA1_Stream0_IRQn 11
#define DFSDM1_FLT0_IRQn 110
#define DFSDM1_FLT1_IRQn 111
typedef struct { volatile uint32_t CR, NDTR, PAR, M0AR; } DMA_Stream_TypeDef;
typedef struct { volatile uint32_t CHCFGR1; } DFSDM_Channel_TypeDef;
typedef struct { uint32_t dummy; } DFSDM_Filter_TypeDef;
typedef struct { uint32_t dummy; } GPIO_TypeDef;
extern DMA_Stream_TypeDef stub_dma1_stream0;
extern DFSDM_Channel_TypeDef stub_dfsdm1_channel0;
extern DFSDM_Filter_TypeDef stub_dfsdm1_filter0;
extern GPIO_TypeDef stub_gpioc, stub_gpiod;
#define DMA1_Stream0 (&stub_dma1_stream0)
#define DFSDM1_Channel0 (&stub_dfsdm1_channel0)
#define DFSDM1_Filter0 (&stub_dfsdm1_filter0)
#define GPIOC (&stub_gpioc)
#define GPIOD (&stub_gpiod)
#define GPIO_PIN_1 (1u << 1)
#define GPIO_PIN_3 (1u << 3)
#define GPIO_AF3_DFSDM1 3u
#define GPIO_MODE_AF_PP 2u
#define GPIO_NOPULL 0u
#define GPIO_SPEED_FREQ_LOW 0u
#define GPIO_SPEED_FREQ_HIGH 2u
typedef struct { uint32_t Pin, Mode, Pull, Speed, Alternate; } GPIO_InitTypeDef;
typedef struct {
  DMA_Stream_TypeDef* Instance;
  struct { uint32_t Request, Direction, PeriphInc, MemInc, PeriphDataAlignment, MemDataAlignment, Mode, Priority, FIFOMode; } Init;
  volatile uint32_t ErrorCode;
} DMA_HandleTypeDef;
typedef struct {
  DFSDM_Channel_TypeDef* Instance;
  struct {
    struct { uint32_t Activation, Selection, Divider; } OutputClock;
    struct { uint32_t Multiplexer, DataPacking, Pins; } Input;
    struct { uint32_t Type, SpiClock; } SerialInterface;
    struct { uint32_t FilterOrder, Oversampling; } Awd;
    int32_t Offset;
    uint32_t RightBitShift;
  } Init;
  uint32_t State;
} DFSDM_Channel_HandleTypeDef;
typedef struct {
  DFSDM_Filter_TypeDef* Instance;
  struct {
    struct { uint32_t Trigger, FastMode, DmaMode; } RegularParam;
    struct { uint32_t Trigger, ScanMode, DmaMode, ExtTrigger, ExtTriggerEdge; } InjectedParam;
    struct { uint32_t SincOrder, Oversampling, IntOversampling; } FilterParam;
  } Init;
  DMA_HandleTypeDef* hdmaReg;
  DMA_HandleTypeDef* hdmaInj;
  uint32_t State;
  volatile uint32_t ErrorCode;
} DFSDM_Filter_HandleTypeDef;
typedef struct { uint64_t PeriphClockSelection; uint32_t Dfsdm1ClockSelection; } RCC_PeriphCLKInitTypeDef;
#define ENABLE 1u
#define DFSDM_CHANNEL_OUTPUT_CLOCK_AUDIO 1u
#define DFSDM_CHANNEL_EXTERNAL_INPUTS 0u
#define DFSDM_CHANNEL_STANDARD_MODE 0u
#define DFSDM_CHANNEL_SAME_CHANNEL_PINS 0u
#define DFSDM_CHANNEL_SPI_RISING 0u
#define DFSDM_CHANNEL_SPI_CLOCK_INTERNAL 1u
#define DFSDM_CHANNEL_FASTSINC_ORDER 0u
#define DFSDM_CHANNEL_0 0x00000001u
#define DFSDM_FILTER_SW_TRIGGER 0u
#define DFSDM_FILTER_SINC3_ORDER 3u
#define DFSDM_FILTER_EXT_TRIG_TIM1_TRGO 0u
#define DFSDM_FILTER_EXT_TRIG_RISING_EDGE 1u
#define DFSDM_FILTER_FASTSINC_ORDER 0u
#define DFSDM_CONTINUOUS_CONV_ON 1u
#define DMA_REQUEST_DFSDM1_FLT0 101u
#define DMA_PERIPH_TO_MEMORY 0u
#define DMA_PINC_DISABLE 0u
#define DMA_MINC_ENABLE 1u
#define DMA_PDATAALIGN_BYTE 0u
#define DMA_PDATAALIGN_WORD 2u
#define DMA_MDATAALIGN_BYTE 0u
#define DMA_MDATAALIGN_WORD 2u
#define DMA_CIRCULAR 1u
#define DMA_PRIORITY_LOW 0u
#define DMA_PRIORITY_HIGH 2u
#define DMA_FIFOMODE_DISABLE 0u
#define DMA_SxCR_EN 1u
#define HAL_DMA_ERROR_NONE 0x00u
#define HAL_DMA_ERROR_TE 0x01u
#define HAL_DMA_ERROR_FE 0x02u
#define HAL_DMA_ERROR_DME 0x04u
#define DFSDM_FILTER_ERROR_NONE 0u
#define DFSDM_FILTER_ERROR_REGULAR_OVERRUN 1u
#define DFSDM_FILTER_ERROR_INJECTED_OVERRUN 2u
#define DFSDM_FILTER_ERROR_DMA 3u
#define DFSDM_CHCFGR1_DFSDMEN (1u << 31)
#define DFSDM_CHCFGR1_CKOUTDIV (0xFFu << 16)
#define RCC_PERIPHCLK_DFSDM1 (1ull << 20)
#define RCC_PERIPHCLK_SAI1 (1ull << 8)
#define RCC_DFSDM1CLKSOURCE_D2PCLK1 0u
#define ALIGN_32BYTES(x) x __attribute__((aligned(32)))
void stub_rcc_dfsdm(int on);
void stub_rcc_other(void);
#define __HAL_RCC_GPIOC_CLK_ENABLE() stub_rcc_other()
#define __HAL_RCC_GPIOD_CLK_ENABLE() stub_rcc_other()
#define __HAL_RCC_DMA1_CLK_ENABLE() stub_rcc_other()
#define __HAL_RCC_C1_DFSDM1_CLK_ENABLE() stub_rcc_dfsdm(1)
#define __HAL_RCC_C1_DFSDM1_CLK_DISABLE() stub_rcc_dfsdm(0)
#define __HAL_RCC_DFSDM1_CLK_ENABLE() stub_rcc_dfsdm(1)
#define __HAL_RCC_DFSDM1_CLK_DISABLE() stub_rcc_dfsdm(0)
#define __HAL_DFSDM_CHANNEL_RESET_HANDLE_STATE(h) ((h)->State = 0)
#define __HAL_DFSDM_FILTER_RESET_HANDLE_STATE(h) ((h)->State = 0)
#define __HAL_LINKDMA(h, field, dma) do { (h)->field = &(dma); } while (0)
void SCB_InvalidateDCache_by_Addr(void* addr, int32_t size);
void SCB_CleanDCache_by_Addr(void* addr, int32_t size);
void HAL_GPIO_Init(GPIO_TypeDef* port, GPIO_InitTypeDef* init);
void HAL_GPIO_DeInit(GPIO_TypeDef* port, uint32_t pin);
void HAL_NVIC_SetPriority(IRQn_Type irq, uint32_t pre, uint32_t sub);
void HAL_NVIC_EnableIRQ(IRQn_Type irq);
void HAL_NVIC_DisableIRQ(IRQn_Type irq);
void HAL_NVIC_ClearPendingIRQ(IRQn_Type irq);
HAL_StatusTypeDef HAL_DMA_Init(DMA_HandleTypeDef* h);
HAL_StatusTypeDef HAL_DMA_DeInit(DMA_HandleTypeDef* h);
void HAL_DMA_IRQHandler(DMA_HandleTypeDef* h);
void HAL_DFSDM_IRQHandler(DFSDM_Filter_HandleTypeDef* h);
HAL_StatusTypeDef HAL_DFSDM_ChannelInit(DFSDM_Channel_HandleTypeDef* h);
HAL_StatusTypeDef HAL_DFSDM_ChannelDeInit(DFSDM_Channel_HandleTypeDef* h);
HAL_StatusTypeDef HAL_DFSDM_FilterInit(DFSDM_Filter_HandleTypeDef* h);
HAL_StatusTypeDef HAL_DFSDM_FilterDeInit(DFSDM_Filter_HandleTypeDef* h);
HAL_StatusTypeDef HAL_DFSDM_FilterConfigRegChannel(DFSDM_Filter_HandleTypeDef* h, uint32_t ch, uint32_t cont);
HAL_StatusTypeDef HAL_DFSDM_FilterRegularStart_DMA(DFSDM_Filter_HandleTypeDef* h, int32_t* buf, uint32_t len);
HAL_StatusTypeDef HAL_DFSDM_FilterRegularStop_DMA(DFSDM_Filter_HandleTypeDef* h);
uint32_t HAL_DFSDM_FilterGetState(DFSDM_Filter_HandleTypeDef* h);
void HAL_RCCEx_GetPeriphCLKConfig(RCC_PeriphCLKInitTypeDef* c);
HAL_StatusTypeDef HAL_RCCEx_PeriphCLKConfig(RCC_PeriphCLKInitTypeDef* c);
uint32_t HAL_RCCEx_GetPeriphCLKFreq(uint64_t clk);
void HAL_Delay(uint32_t ms);
void HAL_DFSDM_FilterErrorCallback(DFSDM_Filter_HandleTypeDef* h);
/* MSP callbacks the driver provides (the real HAL calls them from Init/DeInit). */
void HAL_DFSDM_FilterMspInit(DFSDM_Filter_HandleTypeDef* h);
void HAL_DFSDM_ChannelMspInit(DFSDM_Channel_HandleTypeDef* h);
void HAL_DFSDM_FilterMspDeInit(DFSDM_Filter_HandleTypeDef* h);
void HAL_DFSDM_ChannelMspDeInit(DFSDM_Channel_HandleTypeDef* h);
#ifdef __cplusplus
}
#endif
