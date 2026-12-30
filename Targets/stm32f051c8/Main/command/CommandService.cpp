/**
 * @file CommandService.cpp
 * @brief Command service implementation with built-in command instances
 */

#include "CommandService.hpp"
#include "PingCommand.hpp"

namespace arcana {

/* Global instance */
CommandService commandService;

/* Static command instances */
static PingCommand pingCommand;
static GetCounterCommand getCounterCommand;

void CommandService::init(CounterReader readCounter) {
    getCounterCommand.setReader(readCounter);
    registry_.registerCommand(&pingCommand);
    registry_.registerCommand(&getCounterCommand);
}

} // namespace arcana
