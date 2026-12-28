#include "AppContainer.hpp"
#include "TimerServiceImpl.hpp"
#include "LedServiceImpl.hpp"
#include "SensorServiceImpl.hpp"
#include "LcdServiceImpl.hpp"
#ifdef ARCANA_LIGHT_SENSOR
#include "LightServiceImpl.hpp"
#endif
#include "SdBenchmarkServiceImpl.hpp"
#include "AtsStorageServiceImpl.hpp"
#include "WifiServiceImpl.hpp"
#include "MqttServiceImpl.hpp"
#include "BleServiceImpl.hpp"
#include "OtaServiceImpl.hpp"
#include "IoServiceImpl.hpp"
#include "RegistrationServiceImpl.hpp"
#include "HttpUploadServiceImpl.hpp"
#include "MainViewModel.hpp"
#include "MainView.hpp"
#include "IDisplay.hpp"
#include "Hc08Ble.hpp"
#include "EspFlasher.hpp"
#include "Log.hpp"
#include "EventCodes.hpp"
// new-service:impls (tools/new-service.sh inserts *Impl includes above this line)

namespace arcana {

// Global thread-safe display for ad-hoc status callers
namespace display { IDisplay* g_display = nullptr; }

AppContainer::AppContainer()
    : mTimer(0)
    , mLed(0)
    , mSensor(0)
    , mLcd(0)
#ifdef ARCANA_LIGHT_SENSOR
    , mLight(0)
#endif
    , mSdBench(0)
    , mSdStorage(0)
    , mWifi(0)
    , mMqtt(0)
    , mBle(0)
    , mOta(0)
{
}

AppContainer::~AppContainer() {}

AppContainer& AppContainer::getInstance() {
    static AppContainer sInstance;
    return sInstance;
}

// Static MVVM instances (owned by AppContainer scope)
static lcd::MainViewModel sViewModel;
static lcd::MainView     sMainView;

// One channel for the toasts of all services: only the newest one is shown.
static Observable<ToastModel> sToasts("Toasts");

// ECG callback: Service → AppContainer → View (no direct Service→View coupling)
static void ecgCallback(uint8_t sample) { sMainView.pushEcgSample(sample); }

void AppContainer::run() {
    wireServices();
    wireViews();
    initHAL();
    initServices();
    startServices();
}

void AppContainer::wireServices() {
    mTimer     = &timer::TimerServiceImpl::getInstance();
    mLed       = &led::LedServiceImpl::getInstance();
    mSensor    = &sensor::SensorServiceImpl::getInstance();
    mLcd       = &lcd::LcdServiceImpl::getInstance();
#ifdef ARCANA_LIGHT_SENSOR
    mLight     = &light::LightServiceImpl::getInstance();
#endif
    mSdBench   = &sdbench::SdBenchmarkServiceImpl::getInstance();
    mSdStorage = &atsstorage::AtsStorageServiceImpl::getInstance();
    mWifi      = &wifi::WifiServiceImpl::getInstance();
    mMqtt      = &mqtt::MqttServiceImpl::getInstance();
    mBle       = &ble::BleServiceImpl::getInstance();
    mOta       = &OtaServiceImpl::getInstance();

    // Wire ECG callback: AtsStorage → AppContainer → MainView (decoupled)
    static_cast<atsstorage::AtsStorageServiceImpl*>(mSdStorage)->setEcgCallback(ecgCallback);

    // Wire OTA <- ESP8266
    static_cast<OtaServiceImpl*>(mOta)->input.esp = &Esp8266::getInstance();

    // Wire LED <- Timer
    mLed->input.TimerEvents = mTimer->output.BaseTimer;

    // Wire SdStorage <- Sensor
    mSdStorage->input.SensorData = mSensor->output.DataEvents;

    // Cross-service collaborators: each service depends only on interfaces;
    // concrete instances are bound here (the only place allowed to see *Impl).
    io::IoService*            ioSvc  = &io::IoServiceImpl::getInstance();
    reg::RegistrationService* regSvc = &reg::RegistrationServiceImpl::getInstance();
    mSdStorage->input.Io      = ioSvc;
    mSdStorage->input.SdBench = mSdBench;
    regSvc->input.Storage     = mSdStorage;
    HttpUploadServiceImpl::input.Storage      = mSdStorage;
    HttpUploadServiceImpl::input.Registration = regSvc;
    HttpUploadServiceImpl::input.Io           = ioSvc;

    // Wire toasts: services -> MainViewModel -> LcdEffect -> MainView
    mSdBench->output.Toasts               = &sToasts;
    mSdStorage->output.Toasts             = &sToasts;
    ioSvc->output.Toasts                  = &sToasts;
    HttpUploadServiceImpl::output.Toasts  = &sToasts;

    // Wire MQTT <- WiFi + Sensor + Light
    mMqtt->input.Wifi       = mWifi;
    mMqtt->input.Registration       = regSvc;
    mMqtt->input.Storage            = mSdStorage;
    mMqtt->input.UploadPendingFiles = &HttpUploadServiceImpl::uploadPendingFiles;
    mMqtt->input.SensorData = mSensor->output.DataEvents;
#ifdef ARCANA_LIGHT_SENSOR
    mMqtt->input.LightData  = mLight->output.DataEvents;
#endif

    // Wire BLE <- Sensor + Light (JSON streaming)
    mBle->input.SensorData   = mSensor->output.DataEvents;
    mBle->input.Registration = regSvc;
#ifdef ARCANA_LIGHT_SENSOR
    mBle->input.LightData  = mLight->output.DataEvents;
#endif
    // new-service:wire (tools/new-service.sh inserts getInstance() + Input wiring above this line)
}

void AppContainer::wireViews() {
    // ViewModel ← Service outputs (ViewModel subscribes to data sources)
    sViewModel.input.SensorData   = mSensor->output.DataEvents;
#ifdef ARCANA_LIGHT_SENSOR
    sViewModel.input.LightData    = mLight->output.DataEvents;
#endif
    sViewModel.input.StorageStats = mSdStorage->output.StatsEvents;
    sViewModel.input.SdBenchmark  = mSdBench->output.StatsEvents;
    sViewModel.input.BaseTimer    = mTimer->output.BaseTimer;
    sViewModel.input.MqttConn     = mMqtt->output.ConnectionStatus;
    sViewModel.input.Toasts       = &sToasts;

    // View ← ViewModel + LCD hardware
    sMainView.input.viewModel = &sViewModel;
    sMainView.input.lcd       = &mLcd->getDisplay();
}

void AppContainer::initHAL() {
    mTimer->initHAL();
    mLed->initHAL();
    mSensor->initHAL();
#ifdef ARCANA_LIGHT_SENSOR
    mLight->initHAL();
#endif
    mLcd->initHAL();          // LCD hardware init

    // Global display for ad-hoc status callers (statusLine, headerBar)
    // No MutexDisplay — saves 88B RAM. Ad-hoc callers previously had no
    // mutex either (throwaway Ili9341Lcd instances). Enable MutexDisplay
    // when RAM budget allows.
    display::g_display = &mLcd->getDisplay();
    mSdBench->initHAL();
    mSdStorage->initHAL();
#ifndef ESP_FLASH_MODE
    mWifi->initHAL();
    mMqtt->initHAL();
    Hc08Ble::getInstance().initHAL();
#else
    __HAL_RCC_GPIOG_CLK_ENABLE();
    GPIO_InitTypeDef g={};g.Mode=GPIO_MODE_OUTPUT_PP;g.Speed=GPIO_SPEED_FREQ_HIGH;
    g.Pin=GPIO_PIN_13;HAL_GPIO_Init(GPIOG,&g);HAL_GPIO_WritePin(GPIOG,GPIO_PIN_13,GPIO_PIN_SET);
    g.Pin=GPIO_PIN_14;HAL_GPIO_Init(GPIOG,&g);HAL_GPIO_WritePin(GPIOG,GPIO_PIN_14,GPIO_PIN_SET);
#endif
    // new-service:initHAL (tools/new-service.sh inserts initHAL() calls above this line)
}

void AppContainer::initServices() {
    mTimer->init();
    mLed->init();
    mSensor->init();
#ifdef ARCANA_LIGHT_SENSOR
    mLight->init();
#endif
    mSdBench->init();
    mSdStorage->init();
    mWifi->init();
    mMqtt->init();
    mBle->init();

    // new-service:init (tools/new-service.sh inserts init() calls above this line)

    // View layer init (mutex, queues)
    sMainView.init();
}

void AppContainer::startServices() {
#ifdef ESP_FLASH_MODE
    LOG_I(ats::ErrorSource::System, evt::SYS_ESP_FLASH_MODE);
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
#endif
    mTimer->start();
    mLed->start();

    mSdBench->start();
    mSensor->start();
#ifdef ARCANA_LIGHT_SENSOR
    mLight->start();
#endif
    mSdStorage->start();
    mWifi->start();
    mMqtt->start();
    mBle->start();

    // IO key service (independent KEY1/KEY2 polling task)
    io::IoServiceImpl::getInstance().start();
    // new-service:start (tools/new-service.sh inserts start() calls above this line)

    // View layer start (render task + ViewModel subscriptions)
    sMainView.start();
    sViewModel.init(sMainView.renderTaskHandle());

    // ESP8266 flasher — runs if esp_fw/ exists on SD card
    EspFlasher::run();
}

} // namespace arcana
