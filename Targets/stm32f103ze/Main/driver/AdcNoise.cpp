#include "AdcNoise.hpp"
#include "stm32f1xx_hal.h"

namespace arcana {

static const uint32_t TEMP_CHANNEL = 16;
static const uint32_t EOC_TIMEOUT_LOOPS = 2000;  // a conversion takes about 250 CPU cycles

static void powerUp() {
    __HAL_RCC_ADC1_CLK_ENABLE();
    MODIFY_REG(RCC->CFGR, RCC_CFGR_ADCPRE, RCC_CFGR_ADCPRE_DIV6);  // 72 / 6 = 12 MHz (max 14)
    ADC1->CR1 = 0;
    ADC1->SMPR1 = ADC_SMPR1_SMP16_0 | ADC_SMPR1_SMP16_1;           // 28.5 cycles
    ADC1->SQR1 = 0;                                                // one conversion
    ADC1->SQR3 = TEMP_CHANNEL;
    ADC1->CR2 = ADC_CR2_ADON | ADC_CR2_TSVREFE | ADC_CR2_EXTSEL | ADC_CR2_EXTTRIG;  // software start
    for (volatile uint32_t i = 0; i < 200; i = i + 1) {}           // ADC and sensor start-up
}

bool AdcNoise::sample(uint16_t& out) {
    // Two tasks may ask at the same time; a conversion must not be started or read halfway.
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (!(ADC1->CR2 & ADC_CR2_ADON)) powerUp();
    ADC1->CR2 |= ADC_CR2_SWSTART;
    uint32_t left = EOC_TIMEOUT_LOOPS;
    while (!(ADC1->SR & ADC_SR_EOC) && left > 0) left--;
    out = static_cast<uint16_t>(ADC1->DR);
    __set_PRIMASK(primask);
    return left > 0;
}

} // namespace arcana
