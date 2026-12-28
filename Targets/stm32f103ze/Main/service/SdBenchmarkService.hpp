#pragma once

#include "Observable.hpp"
#include "F103Models.hpp"
#include "ToastModel.hpp"
#include "ServiceTypes.hpp"

namespace arcana {
namespace sdbench {

class SdBenchmarkService {
public:
    struct Output {
        Observable<SdBenchmarkModel>* StatsEvents;
        Observable<ToastModel>*       Toasts;  // set by AppContainer
    };

    Output output;

    virtual ~SdBenchmarkService() {}
    virtual ServiceStatus initHAL() = 0;
    virtual ServiceStatus init() = 0;
    virtual ServiceStatus start() = 0;
    virtual void stop() = 0;
    /** Re-publish SD capacity (e.g. after format) */
    virtual void refreshSdInfo() = 0;

protected:
    SdBenchmarkService() : output() {
        output.StatsEvents = 0;
        output.Toasts = 0;
    }
};

} // namespace sdbench
} // namespace arcana
