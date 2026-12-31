#include <Arduino.h>
#include <math.h>
#include "../common/wire.h"

namespace {
constexpr uint32_t sampleRate = 10000;
constexpr uint32_t rmsSamples = sampleRate / 50;
constexpr uint32_t halfWindow = sampleRate * 5 / 1000;
constexpr uint32_t dmaPairs = 40;
constexpr uint16_t adcMax = 4095;
constexpr uint32_t direction = PB0;

HardwareSerial bus(PA10, PA9);
ADC_HandleTypeDef adc{};
DMA_HandleTypeDef dma{};
TIM_HandleTypeDef timer{};
alignas(4) volatile uint16_t samples[dmaPairs][2];
volatile bool acquisitionError = false;
wire::Line line;

struct Settings {
    unsigned gain = 1000;
    unsigned currentLimit = 600;
    unsigned lightLimit = 50;
    unsigned reference = 3300;
    unsigned bias = 1650;
    uint16_t biasCode = 2048;
    uint32_t currentLimitSquared = 0;
};
Settings settings;

struct Window {
    uint64_t currentSquares = 0;
    uint32_t lightSum = 0;
    uint16_t currentMin = adcMax;
    uint16_t currentMax = 0;
    uint16_t lightMin = adcMax;
    uint16_t lightMax = 0;
    uint16_t lightLast = 0;
    bool highCurrent = false;
    bool highLight = false;
    bool coincident = false;
};
Window window;
struct Report {
    Window window;
    Settings settings;
    uint32_t sequence = 0;
    uint32_t uptime = 0;
    uint32_t base = 0;
};
Report latest;
uint32_t reportCount = 0;
uint32_t reportSequence = 0;
uint32_t baseline = 0;
bool measureBaseline = true;

uint32_t squares[rmsSamples]{};
uint32_t movingSquares = 0;
uint32_t rmsOffset = 0;
uint32_t rmsCount = 0;
struct DelayedSample {
    uint16_t current;
    uint16_t light;
    uint8_t flags;
};
DelayedSample delayLine[halfWindow]{};
uint32_t delayCount = 0;
uint32_t delayOffset = 0;
uint32_t currentAge = 2 * halfWindow + 1;
bool lightWasHigh = false;
uint32_t lightCodeThreshold = 0;

void setThresholds(Settings &config) {
    config.biasCode = (config.bias * adcMax + config.reference / 2) / config.reference;
    const double code = config.currentLimit * 150.0 * adcMax /
                        (config.reference * config.gain);
    const double limit = ceil(code * code * rmsSamples);
    config.currentLimitSquared = limit <= UINT32_MAX ? static_cast<uint32_t>(limit) : UINT32_MAX;
}

void setLightThreshold() {
    lightCodeThreshold = baseline +
        (settings.lightLimit * adcMax * uint64_t{1000} + settings.reference - 1) / settings.reference;
}

void resetWindow(bool newBaseline) {
    measureBaseline = newBaseline;
    window = Window{};
    reportCount = 0;
    movingSquares = 0;
    rmsCount = 0;
    rmsOffset = 0;
    delayCount = 0;
    delayOffset = 0;
    currentAge = 2 * halfWindow + 1;
    lightWasHigh = false;
}

void processPairs(uint32_t begin, uint32_t end) {
    for (uint32_t i = begin; i < end; ++i) {
        const uint16_t current = samples[i][0];
        const uint16_t light = samples[i][1];
        const int32_t centered = static_cast<int32_t>(current) - settings.biasCode;
        const uint32_t square = centered * centered;

        if (rmsCount == rmsSamples) movingSquares -= squares[rmsOffset];
        else ++rmsCount;
        squares[rmsOffset] = square;
        movingSquares += square;
        if (++rmsOffset == rmsSamples) rmsOffset = 0;
        const bool highCurrent = rmsCount == rmsSamples &&
                                 movingSquares >= settings.currentLimitSquared;
        const bool highLight = !measureBaseline &&
                               static_cast<uint32_t>(light) * 1000 >= lightCodeThreshold;
        if (highCurrent) currentAge = 0;
        else if (currentAge <= 2 * halfWindow) ++currentAge;

        // Evaluate each optical sample after collecting the following 5 ms.
        // The youngest high-current result can then be up to 10 ms old.
        const DelayedSample delayed = delayLine[delayOffset];
        const bool lightEdge = highLight && !lightWasHigh;
        delayLine[delayOffset] = {
            current, light,
            static_cast<uint8_t>((highCurrent ? 1 : 0) | (highLight ? 2 : 0) | (lightEdge ? 4 : 0))
        };
        if (++delayOffset == halfWindow) delayOffset = 0;
        lightWasHigh = highLight;
        if (delayCount < halfWindow) {
            ++delayCount;
            continue;
        }

        window.highCurrent |= (delayed.flags & 1) != 0;
        window.highLight |= (delayed.flags & 2) != 0;
        const bool matched = (delayed.flags & 4) && currentAge <= 2 * halfWindow;
        window.coincident |= matched;
        window.highCurrent |= matched;
        const int32_t measured = static_cast<int32_t>(delayed.current) - settings.biasCode;
        window.currentSquares += measured * measured;
        window.lightSum += delayed.light;
        if (delayed.current < window.currentMin) window.currentMin = delayed.current;
        if (delayed.current > window.currentMax) window.currentMax = delayed.current;
        if (delayed.light < window.lightMin) window.lightMin = delayed.light;
        if (delayed.light > window.lightMax) window.lightMax = delayed.light;
        window.lightLast = delayed.light;

        if (++reportCount != sampleRate) continue;

        if (measureBaseline) {
            // Fixed baseline in milli-counts from one second with the light source off.
            baseline = (window.lightSum * uint64_t{1000} + sampleRate / 2) / sampleRate;
            setLightThreshold();
            measureBaseline = false;
        } else {
            latest.window = window;
            latest.settings = settings;
            latest.sequence = ++reportSequence;
            latest.uptime = millis();
            latest.base = baseline;
        }
        window = Window{};
        reportCount = 0;
    }
}

bool startSampling() {
    __HAL_RCC_ADC1_CLK_ENABLE();
    __HAL_RCC_DMA1_CLK_ENABLE();
    __HAL_RCC_TIM3_CLK_ENABLE();
    __HAL_RCC_ADC_CONFIG(RCC_ADCPCLK2_DIV6);
    pinMode(PA0, INPUT_ANALOG);
    pinMode(PA1, INPUT_ANALOG);

    const uint32_t pclk = HAL_RCC_GetPCLK1Freq();
    const uint32_t timerClock = pclk == HAL_RCC_GetHCLKFreq() ? pclk : 2 * pclk;
    if (timerClock % sampleRate != 0) return false;
    timer.Instance = TIM3;
    timer.Init.Prescaler = 0;
    timer.Init.CounterMode = TIM_COUNTERMODE_UP;
    timer.Init.Period = timerClock / sampleRate - 1;
    timer.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
    if (HAL_TIM_Base_Init(&timer) != HAL_OK) return false;
    TIM_MasterConfigTypeDef trigger{};
    trigger.MasterOutputTrigger = TIM_TRGO_UPDATE;
    trigger.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
    if (HAL_TIMEx_MasterConfigSynchronization(&timer, &trigger) != HAL_OK) return false;

    adc.Instance = ADC1;
    adc.Init.ScanConvMode = ADC_SCAN_ENABLE;
    adc.Init.ContinuousConvMode = DISABLE;
    adc.Init.DiscontinuousConvMode = DISABLE;
    adc.Init.ExternalTrigConv = ADC_EXTERNALTRIGCONV_T3_TRGO;
    adc.Init.DataAlign = ADC_DATAALIGN_RIGHT;
    adc.Init.NbrOfConversion = 2;
    if (HAL_ADC_Init(&adc) != HAL_OK) return false;

    ADC_ChannelConfTypeDef channel{};
    channel.Channel = ADC_CHANNEL_0;
    channel.Rank = ADC_REGULAR_RANK_1;
    channel.SamplingTime = ADC_SAMPLETIME_55CYCLES_5;
    if (HAL_ADC_ConfigChannel(&adc, &channel) != HAL_OK) return false;
    channel.Channel = ADC_CHANNEL_1;
    channel.Rank = ADC_REGULAR_RANK_2;
    if (HAL_ADC_ConfigChannel(&adc, &channel) != HAL_OK) return false;
    if (HAL_ADCEx_Calibration_Start(&adc) != HAL_OK) return false;

    dma.Instance = DMA1_Channel1;
    dma.Init.Direction = DMA_PERIPH_TO_MEMORY;
    dma.Init.PeriphInc = DMA_PINC_DISABLE;
    dma.Init.MemInc = DMA_MINC_ENABLE;
    dma.Init.PeriphDataAlignment = DMA_PDATAALIGN_HALFWORD;
    dma.Init.MemDataAlignment = DMA_MDATAALIGN_HALFWORD;
    dma.Init.Mode = DMA_CIRCULAR;
    dma.Init.Priority = DMA_PRIORITY_HIGH;
    if (HAL_DMA_Init(&dma) != HAL_OK) return false;
    __HAL_LINKDMA(&adc, DMA_Handle, dma);
    HAL_NVIC_SetPriority(DMA1_Channel1_IRQn, 2, 0);
    HAL_NVIC_EnableIRQ(DMA1_Channel1_IRQn);
    if (HAL_ADC_Start_DMA(&adc, reinterpret_cast<uint32_t *>(
            const_cast<uint16_t *>(&samples[0][0])), dmaPairs * 2) != HAL_OK) return false;
    return HAL_TIM_Base_Start(&timer) == HAL_OK;
}

void respond(const char *request) {
    delayMicroseconds(150); // Let the Gateway turn its driver off after the request.
    if (acquisitionError) {
        wire::send(bus, direction, "ERR,ADC_DMA");
        return;
    }
    if (strcmp(request, "BASE") == 0) {
        noInterrupts();
        resetWindow(true);
        latest.sequence = 0;
        interrupts();
        wire::send(bus, direction, "OK,BASE");
        return;
    }
    if (strncmp(request, "SET,", 4) == 0) {
        Settings config;
        char extra;
        if (sscanf(request, "SET,%u,%u,%u,%u,%u%c", &config.gain, &config.currentLimit,
                   &config.lightLimit, &config.reference, &config.bias, &extra) != 5 ||
            config.gain < 1 || config.gain > 100000 ||
            config.currentLimit < 1 || config.currentLimit > 50000 ||
            config.lightLimit < 1 || config.lightLimit > 3600 ||
            config.reference < 2500 || config.reference > 3600 ||
            config.bias >= config.reference) {
            wire::send(bus, direction, "ERR,SET");
            return;
        }
        setThresholds(config);
        noInterrupts();
        settings = config;
        setLightThreshold();
        resetWindow(measureBaseline);
        latest.sequence = 0;
        interrupts();
        wire::send(bus, direction, "OK,SET");
        return;
    }
    if (strcmp(request, "POLL") != 0) return;

    noInterrupts();
    const Report report = latest;
    interrupts();
    if (!report.sequence) {
        wire::send(bus, direction, "WAIT");
        return;
    }

    const Window &w = report.window;
    const Settings &c = report.settings;
    const unsigned raw = lround(sqrt(static_cast<double>(w.currentSquares) / sampleRate) *
                                 c.reference * 1000.0 / (adcMax * 150.0));
    const unsigned adjusted = (raw * c.gain + 500) / 1000;
    const unsigned base = (report.base * uint64_t{c.reference} + 2047500) / 4095000;
    const int deltaCode = w.lightMax * 1000 - static_cast<int>(report.base);
    const unsigned delta = deltaCode > 0 ?
        (deltaCode * uint64_t{c.reference} + 2047500) / 4095000 : 0;
    const unsigned clip = ((w.currentMin == 0 || w.currentMax == adcMax) ? 1 : 0) |
                          ((w.lightMin == 0 || w.lightMax == adcMax) ? 2 : 0);
    const unsigned level = w.coincident ? 2 : (w.highCurrent || w.highLight ? 1 : 0);

    char payload[wire::capacity];
    snprintf(payload, sizeof(payload),
             "DATA,%lu,%lu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
             static_cast<unsigned long>(report.sequence), static_cast<unsigned long>(report.uptime),
             level, static_cast<unsigned>(w.highCurrent), static_cast<unsigned>(w.highLight),
             raw, adjusted, static_cast<unsigned>(w.currentMin), static_cast<unsigned>(w.currentMax),
             static_cast<unsigned>(w.lightMin), static_cast<unsigned>(w.lightMax), base, delta,
             static_cast<unsigned>(w.lightLast), clip, c.gain, c.currentLimit, c.lightLimit,
             c.reference, c.bias);
    wire::send(bus, direction, payload);
}
} // namespace

extern "C" void DMA1_Channel1_IRQHandler() {
    // Both flags pending means a half-buffer was not handled before DMA advanced again.
    if (__HAL_DMA_GET_FLAG(&dma, DMA_FLAG_HT1) && __HAL_DMA_GET_FLAG(&dma, DMA_FLAG_TC1)) {
        acquisitionError = true;
    }
    HAL_DMA_IRQHandler(&dma);
}

extern "C" void HAL_ADC_ConvHalfCpltCallback(ADC_HandleTypeDef *handle) {
    if (handle == &adc) processPairs(0, dmaPairs / 2);
}

extern "C" void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef *handle) {
    if (handle == &adc) processPairs(dmaPairs / 2, dmaPairs);
}

extern "C" void HAL_ADC_ErrorCallback(ADC_HandleTypeDef *handle) {
    if (handle == &adc) acquisitionError = true;
}

void setup() {
    pinMode(direction, OUTPUT);
    digitalWrite(direction, LOW);
    bus.begin(wire::baud, SERIAL_8N1);
    setThresholds(settings);
    if (!startSampling()) acquisitionError = true;
}

void loop() {
    while (bus.available()) {
        if (line.push(bus.read()) && line.check()) respond(line.text);
    }
}
