/**
 * @file udp_server.h
 * @brief UDP server for simple command reception.
 *
 * UDP server listens on a configurable port and receives
 * text commands for display control. UDP is ideal for
 * fast, stateless commands from other devices on the network
 * (e.g., Home Assistant, Node-RED, Python scripts).
 *
 * ## Command Format
 *
 * One JSON command per packet, using the shared show grammar
 * (see show_request.h). The JSON result is sent back to the sender.
 *
 * Examples:
 * ```json
 * {"cmd":"text","text":"HELLO"}
 * {"name":"goal","lifetime":"once","screens":1,"s0_type":"text","s0_text":"GOAL!","s0_dur":5}
 * {"cmd":"delete","name":"goal"}
 * {"cmd":"score","dl":1,"dr":0}
 * {"cmd":"clear"}
 * {"cmd":"status"}
 * ```
 *
 * @note UDP is an unreliable protocol — packets may be lost.
 *       For critical operations (configuration), use HTTP.
 */

#ifndef UDP_SERVER_H
#define UDP_SERVER_H

#include <cstdint>

// ============================================================================
// --- UDP SERVER API ---
// ============================================================================

/**
 * @brief Starts UDP server on given port.
 *
 * @param port  Port for UDP listener (default: 5000)
 * @return      true if server started successfully
 */
bool udp_server_start(uint16_t port);

/**
 * @brief Stops UDP server.
 */
void udp_server_stop();

/**
 * @brief Checks if UDP server is active.
 *
 * @return true if server is running
 */
bool udp_server_is_running();

#endif // UDP_SERVER_H
