// Disable precompiled headers if not using pch.h, or include "pch.h" at the very top.
#include <windows.h>
#include <sensorsapi.h>
#include <sensors.h>
#include <propvarutil.h>
#include <timeprov.h>
#include <atomic>
#include <cmath>
#include <climits>
#include <cstring>
#include <new>

#pragma comment(lib, "sensorsapi.lib")
#pragma comment(lib, "portabledeviceguids.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "ole32.lib")

// ============================================================================
// Configuration
// ============================================================================
constexpr LONGLONG  DRIVER_LATENCY_100NS = 100000;       // 10 ms compensation
constexpr ULONGLONG ONE_SECOND_100NS = 10000000ULL;
constexpr ULONGLONG ONE_MILLISECOND_100NS = 10000ULL;
constexpr int       REQUIRED_WARMUP_FIXES = 3;
constexpr DWORD     GPS_ACQUIRE_TIMEOUT_MS = 45000;
constexpr double    MAX_ERROR_RADIUS_METERS = 1000.0;

// ============================================================================
// Global state
// These globals are initialised in TimeProvOpen and destroyed only after the
// worker thread has terminated in TimeProvClose.
// ============================================================================
TimeProvSysCallbacks g_cb = {};
CRITICAL_SECTION     g_SampleLock;
bool                 g_SampleLockInitialized = false;
TimeSample           g_LatestSample = {};
bool                 g_HasValidSample = false;
bool                 g_SyncRequested = false;
int                  g_ConsecutiveCleanFixes = 0;

HANDLE g_WorkerThread = nullptr;
HANDLE g_StopEvent = nullptr;
HANDLE g_WakeGpsEvent = nullptr;
HANDLE g_SampleDeliveredEvent = nullptr;

constexpr ULONG_PTR TIMEPROV_HANDLE_VALUE = 1;

// ============================================================================
// Small helpers
// ============================================================================
void ResetFixState(bool invalidatePendingSample)
{
    if (!g_SampleLockInitialized)
        return;

    EnterCriticalSection(&g_SampleLock);
    g_ConsecutiveCleanFixes = 0;
    if (invalidatePendingSample) {
        g_HasValidSample = false;
        ZeroMemory(&g_LatestSample, sizeof(g_LatestSample));
    }
    LeaveCriticalSection(&g_SampleLock);
}

bool TryComputeOffset(ULONGLONG gpsTime100ns,
                      ULONGLONG systemTime100ns,
                      LONGLONG& offset100ns)
{
    // FILETIME values used here are non-negative. Convert before subtracting;
    // never perform unsigned subtraction and cast the wrapped result.
    if (gpsTime100ns > static_cast<ULONGLONG>(LLONG_MAX) ||
        systemTime100ns > static_cast<ULONGLONG>(LLONG_MAX)) {
        return false;
    }

    const LONGLONG gps = static_cast<LONGLONG>(gpsTime100ns);
    const LONGLONG system = static_cast<LONGLONG>(systemTime100ns);
    const LONGLONG difference = gps - system;

    if (difference > LLONG_MAX - DRIVER_LATENCY_100NS)
        return false;

    offset100ns = difference + DRIVER_LATENCY_100NS;
    return true;
}

enum class ErrorRadiusStatus {
    Unknown, // Driver does not expose this optional property.
    Acceptable,
    Unacceptable
};

ErrorRadiusStatus ReadSensorErrorRadius(ISensorDataReport* report,
                                        double& radiusMeters)
{
    PROPVARIANT value;
    PropVariantInit(&value);
    const HRESULT hr = report->GetSensorValue(
        SENSOR_DATA_TYPE_ERROR_RADIUS_METERS, &value);

    ErrorRadiusStatus status = ErrorRadiusStatus::Unknown;
    if (SUCCEEDED(hr)) {
        if (value.vt == VT_R8 && std::isfinite(value.dblVal) &&
            value.dblVal >= 0.0 && value.dblVal < MAX_ERROR_RADIUS_METERS) {
            radiusMeters = value.dblVal;
            status = ErrorRadiusStatus::Acceptable;
        } else {
            status = ErrorRadiusStatus::Unacceptable;
        }
    }

    PropVariantClear(&value);
    return status;
}

bool ReadSensorTimestamp(ISensorDataReport* report, ULONGLONG& timestamp100ns)
{
    PROPVARIANT value;
    PropVariantInit(&value);
    const HRESULT hr = report->GetSensorValue(SENSOR_DATA_TYPE_TIMESTAMP, &value);

    bool valid = false;
    if (SUCCEEDED(hr) && value.vt == VT_FILETIME) {
        ULARGE_INTEGER fileTime = {};
        fileTime.LowPart = value.filetime.dwLowDateTime;
        fileTime.HighPart = value.filetime.dwHighDateTime;
        timestamp100ns = fileTime.QuadPart;
        valid = true;
    }

    PropVariantClear(&value);
    return valid;
}

// ============================================================================
// ISensorEvents implementation
// ============================================================================
class CSensorEvents final : public ISensorEvents {
private:
    std::atomic<ULONG> m_cRef{ 1 };

public:
    ~CSensorEvents() = default;

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;

        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ISensorEvents)) {
            *ppv = static_cast<ISensorEvents*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override
    {
        return ++m_cRef;
    }

    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG refs = --m_cRef;
        if (refs == 0)
            delete this;
        return refs;
    }

    STDMETHODIMP OnStateChanged(ISensor*, SensorState state) override
    {
        if (state != SENSOR_STATE_READY)
            ResetFixState(true);
        return S_OK;
    }

    STDMETHODIMP OnDataUpdated(ISensor*, ISensorDataReport* newData) override
    {
        if (!newData)
            return E_INVALIDARG;

        // Capture the system clock as close as possible to report delivery.
        ULONGLONG systemTime100ns = 0;
        ULONGLONG systemTickCount = 0;
        LONGLONG systemPhaseOffset = 0;

        if (g_cb.pfnGetTimeSysInfo) {
            if (FAILED(g_cb.pfnGetTimeSysInfo(TSI_CurrentTime, &systemTime100ns)) ||
                FAILED(g_cb.pfnGetTimeSysInfo(TSI_TickCount, &systemTickCount)) ||
                FAILED(g_cb.pfnGetTimeSysInfo(TSI_PhaseOffset, &systemPhaseOffset))) {
                ResetFixState(false);
                return S_OK;
            }
        } else {
            FILETIME systemFileTime = {};
            GetSystemTimePreciseAsFileTime(&systemFileTime);
            ULARGE_INTEGER value = {};
            value.LowPart = systemFileTime.dwLowDateTime;
            value.HighPart = systemFileTime.dwHighDateTime;
            systemTime100ns = value.QuadPart;
            ResetFixState(false);
            return S_OK; // W32Time metadata is unavailable; do not publish a partial sample.
        }

        // Error radius describes position accuracy, not clock accuracy.
        // Reject an explicitly malformed/poor value, but preserve compatibility
        // with drivers that do not publish this optional property. Unknown and
        // acceptable values are deliberately treated as distinct states here.
        double errorRadiusMeters = 0.0;
        const ErrorRadiusStatus radiusStatus =
            ReadSensorErrorRadius(newData, errorRadiusMeters);
        if (radiusStatus == ErrorRadiusStatus::Unacceptable) {
            ResetFixState(false);
            return S_OK;
        }
        UNREFERENCED_PARAMETER(errorRadiusMeters);

        ULONGLONG gpsTime100ns = 0;
        if (!ReadSensorTimestamp(newData, gpsTime100ns)) {
            ResetFixState(false);
            return S_OK;
        }

        // Preserve the original policy: reject timestamps whose sub-second
        // component is at least 1 ms. A rejected report breaks the clean run.
        if ((gpsTime100ns % ONE_SECOND_100NS) >= ONE_MILLISECOND_100NS) {
            ResetFixState(false);
            return S_OK;
        }

        LONGLONG offset100ns = 0;
        if (!TryComputeOffset(gpsTime100ns, systemTime100ns, offset100ns)) {
            ResetFixState(false);
            return S_OK;
        }

        bool alertW32Time = false;
        EnterCriticalSection(&g_SampleLock);
        ++g_ConsecutiveCleanFixes;

        if (g_ConsecutiveCleanFixes >= REQUIRED_WARMUP_FIXES && g_SyncRequested) {
            ZeroMemory(&g_LatestSample, sizeof(g_LatestSample));
            g_LatestSample.dwSize = sizeof(TimeSample);
            g_LatestSample.dwRefid = 0x00535047; // "GPS\0"
            g_LatestSample.toOffset = offset100ns;
            g_LatestSample.toDelay = 0;
            g_LatestSample.tpDispersion = 200000; // 20 ms estimate; validate for your receiver.
            g_LatestSample.nSysTickCount = systemTickCount;
            g_LatestSample.nSysPhaseOffset = systemPhaseOffset;
            g_LatestSample.nStratum = 0;
            g_LatestSample.dwTSFlags = TSF_Hardware;
            wcscpy_s(g_LatestSample.wszUniqueName, L"WWAN_GPS_Sensor");

            if (!g_HasValidSample) {
                g_HasValidSample = true;
                alertW32Time = true;
            }
        }
        LeaveCriticalSection(&g_SampleLock);

        if (alertW32Time && g_cb.pfnAlertSamplesAvail)
            g_cb.pfnAlertSamplesAvail();

        return S_OK;
    }

    STDMETHODIMP OnEvent(ISensor*, REFGUID, IPortableDeviceValues*) override
    {
        return S_OK;
    }

    STDMETHODIMP OnLeave(REFSENSOR_ID) override
    {
        ResetFixState(true);
        return S_OK;
    }
};

// ============================================================================
// GPS sensor lifetime helpers
// ============================================================================
ISensor* AcquireAndStartGps(ISensorManager* manager, CSensorEvents* events)
{
    if (!manager || !events)
        return nullptr;

    ISensorCollection* collection = nullptr;
    HRESULT hr = manager->GetSensorsByType(SENSOR_TYPE_LOCATION_GPS, &collection);
    if (FAILED(hr) || !collection)
        return nullptr;

    ULONG count = 0;
    hr = collection->GetCount(&count);
    if (FAILED(hr) || count == 0) {
        collection->Release();
        return nullptr;
    }

    ISensor* sensor = nullptr;
    hr = collection->GetAt(0, &sensor);
    collection->Release();
    if (FAILED(hr) || !sensor)
        return nullptr;

    IPortableDeviceValues* properties = nullptr;
    hr = CoCreateInstance(CLSID_PortableDeviceValues, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&properties));
    if (SUCCEEDED(hr) && properties) {
        hr = properties->SetUnsignedIntegerValue(
            SENSOR_PROPERTY_CURRENT_REPORT_INTERVAL, 1000);
        if (SUCCEEDED(hr)) {
            IPortableDeviceValues* results = nullptr;
            hr = sensor->SetProperties(properties, &results);
            if (results)
                results->Release();
        }
        properties->Release();
    }
    // Report interval is a preference; failure is non-fatal because the sensor
    // may still provide useful updates at its default interval.

    hr = sensor->SetEventSink(events);
    if (FAILED(hr)) {
        sensor->Release();
        return nullptr;
    }

    return sensor;
}

void ReleaseAndStopGps(ISensor** sensor)
{
    if (sensor && *sensor) {
        (*sensor)->SetEventSink(nullptr);
        (*sensor)->Release();
        *sensor = nullptr;
    }
}

// ============================================================================
// Background worker
// ============================================================================
DWORD WINAPI OnDemandGpsWorkerThread(LPVOID)
{
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(coHr))
        return 1;

    ISensorManager* sensorManager = nullptr;
    CSensorEvents* sensorEvents = new (std::nothrow) CSensorEvents();

    if (sensorEvents) {
        HRESULT hr = CoCreateInstance(CLSID_SensorManager, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sensorManager));
        if (FAILED(hr))
            sensorManager = nullptr;
    }

    HANDLE idleWaitHandles[2] = { g_StopEvent, g_WakeGpsEvent };
    HANDLE activeWaitHandles[2] = { g_StopEvent, g_SampleDeliveredEvent };

    for (;;) {
        const DWORD waitResult = WaitForMultipleObjects(
            2, idleWaitHandles, FALSE, INFINITE);
        if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_FAILED)
            break;
        if (waitResult != WAIT_OBJECT_0 + 1)
            continue;

        EnterCriticalSection(&g_SampleLock);
        g_ConsecutiveCleanFixes = 0;
        g_HasValidSample = false;
        ZeroMemory(&g_LatestSample, sizeof(g_LatestSample));
        g_SyncRequested = true;
        LeaveCriticalSection(&g_SampleLock);

        // Clear a stale delivery signal before beginning this acquisition.
        if (g_SampleDeliveredEvent)
            ResetEvent(g_SampleDeliveredEvent);

        if (!sensorManager && sensorEvents) {
            HRESULT hr = CoCreateInstance(CLSID_SensorManager, nullptr,
                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sensorManager));
            if (FAILED(hr))
                sensorManager = nullptr;
        }

        ISensor* activeSensor = AcquireAndStartGps(sensorManager, sensorEvents);
        if (activeSensor) {
            const DWORD activeResult = WaitForMultipleObjects(
                2, activeWaitHandles, FALSE, GPS_ACQUIRE_TIMEOUT_MS);
            ReleaseAndStopGps(&activeSensor);

            if (activeResult == WAIT_OBJECT_0 || activeResult == WAIT_FAILED)
                break;
        }

        EnterCriticalSection(&g_SampleLock);
        g_SyncRequested = false;
        g_HasValidSample = false;
        g_ConsecutiveCleanFixes = 0;
        ZeroMemory(&g_LatestSample, sizeof(g_LatestSample));
        LeaveCriticalSection(&g_SampleLock);
    }

    if (sensorManager)
        sensorManager->Release();
    if (sensorEvents)
        sensorEvents->Release();

    CoUninitialize();
    return 0;
}

// ============================================================================
// W32Time provider exports
// Export names/calling conventions remain the responsibility of Exports.def.
// ============================================================================
extern "C" HRESULT CALLBACK TimeProvOpen(
    _In_ WCHAR* wszName,
    _In_ TimeProvSysCallbacks* pSysCallbacks,
    _Out_ TimeProvHandle* phTimeProv)
{
    UNREFERENCED_PARAMETER(wszName);

    if (!pSysCallbacks || !phTimeProv)
        return E_INVALIDARG;

    *phTimeProv = nullptr;
    g_cb = *pSysCallbacks;
    HRESULT initFailure = E_FAIL;

    if (!InitializeCriticalSectionEx(&g_SampleLock, 0, 0))
        return HRESULT_FROM_WIN32(GetLastError());
    g_SampleLockInitialized = true;

    g_StopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_WakeGpsEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_SampleDeliveredEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (!g_StopEvent || !g_WakeGpsEvent || !g_SampleDeliveredEvent) {
        initFailure = HRESULT_FROM_WIN32(GetLastError());
        goto InitFailure;
    }

    g_WorkerThread = CreateThread(nullptr, 0,
        OnDemandGpsWorkerThread, nullptr, 0, nullptr);
    if (!g_WorkerThread) {
        initFailure = HRESULT_FROM_WIN32(GetLastError());
        goto InitFailure;
    }

    *phTimeProv = reinterpret_cast<TimeProvHandle>(TIMEPROV_HANDLE_VALUE);
    return S_OK;

InitFailure:
    if (g_StopEvent) { CloseHandle(g_StopEvent); g_StopEvent = nullptr; }
    if (g_WakeGpsEvent) { CloseHandle(g_WakeGpsEvent); g_WakeGpsEvent = nullptr; }
    if (g_SampleDeliveredEvent) {
        CloseHandle(g_SampleDeliveredEvent);
        g_SampleDeliveredEvent = nullptr;
    }
    if (g_SampleLockInitialized) {
        DeleteCriticalSection(&g_SampleLock);
        g_SampleLockInitialized = false;
    }
    g_cb = {};
    return initFailure;
}

extern "C" HRESULT CALLBACK TimeProvCommand(
    _In_ TimeProvHandle hTimeProv,
    _In_ TimeProvCmd eCmd,
    _In_ PVOID pvArgs)
{
    if (hTimeProv != reinterpret_cast<TimeProvHandle>(TIMEPROV_HANDLE_VALUE))
        return E_HANDLE;

    switch (eCmd) {
    case TPC_GetSamples: {
        auto* args = static_cast<TpcGetSamplesArgs*>(pvArgs);
        if (!args || !args->pbSampleBuf)
            return E_INVALIDARG;

        if (args->cbSampleBuf < sizeof(TimeSample)) {
            args->dwSamplesReturned = 0;
            args->dwSamplesAvailable = 0;
            return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        }

        bool wakeWorker = false;
        EnterCriticalSection(&g_SampleLock);
        if (g_HasValidSample) {
            memcpy(args->pbSampleBuf, &g_LatestSample, sizeof(TimeSample));
            args->dwSamplesReturned = 1;
            args->dwSamplesAvailable = 1;
            g_HasValidSample = false;
            g_SyncRequested = false;
            LeaveCriticalSection(&g_SampleLock);

            if (g_SampleDeliveredEvent)
                SetEvent(g_SampleDeliveredEvent);
        } else {
            args->dwSamplesReturned = 0;
            args->dwSamplesAvailable = 0;
            wakeWorker = !g_SyncRequested;
            LeaveCriticalSection(&g_SampleLock);

            if (wakeWorker && g_WakeGpsEvent)
                SetEvent(g_WakeGpsEvent);
        }
        return S_OK;
    }

    case TPC_TimeJumped:
        ResetFixState(true);
        return S_OK;

    case TPC_PollIntervalChanged:
    case TPC_UpdateConfig:
    case TPC_NetTopoChange:
    case TPC_Query:
    case TPC_Shutdown:
        return S_OK;

    default:
        return E_NOTIMPL;
    }
}

extern "C" HRESULT CALLBACK TimeProvClose(_In_ TimeProvHandle hTimeProv)
{
    if (hTimeProv != reinterpret_cast<TimeProvHandle>(TIMEPROV_HANDLE_VALUE))
        return E_HANDLE;

    if (g_StopEvent)
        SetEvent(g_StopEvent);

    // Do not destroy handles or the critical section while the worker may
    // still be using them. An infinite join is deliberate: a timed-out join
    // followed by cleanup would permit use-after-close/use-after-free.
    if (g_WorkerThread) {
        WaitForSingleObject(g_WorkerThread, INFINITE);
        CloseHandle(g_WorkerThread);
        g_WorkerThread = nullptr;
    }

    if (g_StopEvent) { CloseHandle(g_StopEvent); g_StopEvent = nullptr; }
    if (g_WakeGpsEvent) { CloseHandle(g_WakeGpsEvent); g_WakeGpsEvent = nullptr; }
    if (g_SampleDeliveredEvent) {
        CloseHandle(g_SampleDeliveredEvent);
        g_SampleDeliveredEvent = nullptr;
    }

    if (g_SampleLockInitialized) {
        DeleteCriticalSection(&g_SampleLock);
        g_SampleLockInitialized = false;
    }

    g_cb = {};
    ZeroMemory(&g_LatestSample, sizeof(g_LatestSample));
    g_HasValidSample = false;
    g_SyncRequested = false;
    g_ConsecutiveCleanFixes = 0;
    return S_OK;
}

BOOL APIENTRY DllMain(
    _In_ HMODULE hModule,
    _In_ DWORD ul_reason_for_call,
    _In_opt_ LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(lpReserved);
    if (ul_reason_for_call == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(hModule);
    return TRUE;
}
