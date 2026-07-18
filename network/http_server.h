/**
 * @file http_server.h
 * @brief HTTP server s REST API pro ovládání split-flap displeje.
 *
 * Implementuje HTTP/1.1 server přes lwIP TCP API. Poskytuje:
 *
 * ## REST API Endpoints
 *
 * | Metoda | URL              | Popis                                      |
 * |--------|------------------|--------------------------------------------|
 * | GET    | /                | Web UI (HTML stránka)                      |
 * | GET    | /api/status      | Stav systému + show stack + skóre (JSON)   |
 * | GET    | /api/config      | Celá konfigurace (JSON)                    |
 * | GET    | /api/shows       | Kompletní stack včetně screenů (pro editor)|
 * | POST   | /api/show        | Push show (grammar: show_request.h; in_place)|
 * | POST   | /api/show/delete | Smazat show podle jména (body: name)       |
 * | POST   | /api/show/move   | Posunout show ve stacku (name, dir: ±1)    |
 * | POST   | /api/text        | Quick text — permanentní show "text"       |
 * | POST   | /api/score       | Skóre: left/right (set) nebo dl/dr (delta) |
 * | POST   | /api/clear       | Prázdný displej + vyprázdnit celý stack    |
 * | POST   | /api/step        | Ruční krok digitu (body: digit)            |
 * | POST   | /api/config      | Uložit konfiguraci (body: JSON)            |
 * | POST   | /api/calibrate   | Spustit kalibraci                          |
 * | POST   | /api/reboot      | Restart systému                            |
 * | POST   | /api/reset       | Factory reset                              |
 *
 * ## Web UI
 *
 * HTML/CSS/JS je generováno modulem web/web_ui a servírováno
 * jako komprimovaný statický obsah. Web UI komunikuje s REST API
 * přes AJAX (fetch API).
 *
 * @note HTTP server je limitován pamětí Pica. Velké odpovědi
 *       jsou odesílány po částech (chunked-like, ale ne HTTP chunked
 *       transfer — lwIP TCP write s fragmentací).
 */

#ifndef HTTP_SERVER_H
#define HTTP_SERVER_H

#include <cstdint>

// ============================================================================
// --- HTTP SERVER API ---
// ============================================================================

/**
 * @brief Spustí HTTP server na daném portu.
 *
 * Vytvoří TCP listener a nastaví accept callback.
 *
 * @param port  Port pro HTTP server (default: 80)
 * @return      true pokud server startoval úspěšně
 */
bool http_server_start(uint16_t port);

/**
 * @brief Zastaví HTTP server.
 */
void http_server_stop();

/**
 * @brief Zjistí, zda je HTTP server aktivní.
 *
 * @return true pokud server běží
 */
bool http_server_is_running();

#endif // HTTP_SERVER_H
