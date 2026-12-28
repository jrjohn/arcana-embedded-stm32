/**
 * @file GetCounterCommand.hpp
 * @brief Sensor::GetCounter command — reports the value of the counter it was given
 */

#ifndef ARCANA_GET_COUNTER_COMMAND_HPP
#define ARCANA_GET_COUNTER_COMMAND_HPP

#include "ICommand.hpp"

namespace arcana {

/** Reads the counter. App.cpp passes it in: a command knows no service. */
using CounterReader = uint32_t (*)();

/**
 * @brief GetCounter command (Sensor cluster, ID 0x01)
 *
 * Returns the current counter value as 4 bytes LE.
 */
class GetCounterCommand : public ICommand {
public:
    void setReader(CounterReader reader) { reader_ = reader; }

    CommandKey getKey() const override {
        return {Cluster::Sensor, SensorCommand::GetCounter};
    }

    void execute(const CommandRequest& request, CommandResponseModel& response) override {
        (void)request;
        if (!reader_) {
            response.status = CommandStatus::Error;
            return;
        }
        response.setUint32(reader_());
        response.status = CommandStatus::Success;
    }

private:
    CounterReader reader_ = nullptr;
};

} // namespace arcana

#endif /* ARCANA_GET_COUNTER_COMMAND_HPP */
