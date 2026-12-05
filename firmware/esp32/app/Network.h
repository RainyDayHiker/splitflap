/*
   Copyright 2021 Scott Bezek and the splitflap contributors

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

	   http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
*/
#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <lwip/apps/sntp.h>
#include <time.h>
#include <esp_ping.h>
#include <ping/ping_sock.h>

#include "../core/logger.h"
#include "../core/task.h"
#include "../splitflap/display_task.h"
#include "SimpleWebServer.h"

enum class WiFiState
{
	DISCONNECTED,
	CONNECTING,
	CONNECTED,
	READY,
	ERROR
};

// Forward declare to make interconnected headers happy
class SimpleWebServer;

class Network : public Task<Network>
{
	friend class Task<Network>; // Allow base Task to invoke protected run()

public:
	Network(DisplayTask &display_task, SimpleWebServer &webServer, Logger &logger, const uint8_t task_core = 0);

	bool HandleCaptivePortal(String serverHostname);

	void Setup();

protected:
	void run();

private:
	void ConfigModeStart();
	void ConfigModeStop(String ssid = "", String password = "");
	void UpdateSSID(String ssid, String password);

	void RedirectToConfig();

	void HandleWifiSetup();

	void HandleConfigPage();
	void UpdateNetworkSettings();
	void GetNetworkList();

	void updateDisplayStatus();
	void ensureMDNS();
	void stopMDNS();
	void restartMDNS();

	// WiFi health monitoring and recovery
	void registerWiFiEvents();
	void onWiFiConnected(uint32_t now);
	void onWiFiDisconnected(uint32_t now);
	void checkWiFiHealth();
	void attemptWiFiRecovery();
	void rebootForRecovery(const char *reason);
	void applyRadioSettings();
	bool pingGateway();
	void logNetworkState(const char *context);
	static const char *wifiStatusToString(wl_status_t status);
	static const char *wifiEventToString(WiFiEvent_t event);

	DisplayTask &displayTask;
	SimpleWebServer &webServer;
	Logger &logger;

	bool inConfigMode;
	bool attemptingNewSSID;
	String hostNameFQDN;
	String apHostName;

	String lastStatusSSID;
	wl_status_t lastWifiStatus;
	bool mdnsStarted;

	// Health monitoring state
	uint32_t lastConnectedMillis;      // Last time WiFi was confirmed working
	uint32_t disconnectedSinceMillis;  // When the current disconnect started
	uint32_t lastGatewayPingMillis;    // Last time we pinged the gateway
	uint32_t lastRecoveryAttemptMillis; // Last time attemptWiFiRecovery() ran
	uint32_t recoveryAttempts;         // Recovery attempts since the gateway was last confirmed reachable
	uint32_t consecutivePingFailures;  // Gateway pings failed in a row
	uint32_t gatewayUnreachableSinceMillis; // When gateway pings started failing (0 = reachable)
	bool gatewayReachable;             // Last known gateway ping result
	uint32_t lastPeriodicLogMillis;    // For periodic state logging

	// Incremented from the WiFi event task on every GOT_IP so run() can detect a
	// disconnect/reconnect that completed between its 1s status polls.
	volatile uint32_t gotIpEventCount;
	uint32_t lastSeenGotIpEventCount;

	static const uint32_t GATEWAY_PING_INTERVAL_MS = 60000;        // Ping gateway every 60s while healthy
	static const uint32_t GATEWAY_PING_RETRY_INTERVAL_MS = 10000;  // Re-ping every 10s after a failure
	static const uint32_t PING_FAILURES_BEFORE_RECOVERY = 3;       // Consecutive failed pings before forcing a reconnect
	static const uint32_t SOFT_RECONNECT_TIMEOUT_MS = 30000;       // Give the framework's auto-reconnect 30s before we step in
	static const uint32_t RECOVERY_RETRY_INTERVAL_MS = 30000;      // Then retry (escalating) every 30s
	static const uint32_t SOFT_RECOVERY_ATTEMPTS = 2;              // Attempts 1..2 are soft, 3+ are hard (radio restart)
	static const uint32_t REBOOT_TIMEOUT_MS = 600000;              // Reboot after 10 min disconnected / gateway unreachable
	static const uint32_t PERIODIC_LOG_INTERVAL_MS = 300000;       // Log full state every 5 min
	static const uint32_t MDNS_RESTART_DELAY_MS = 2000;            // Wait 2s after connect before mDNS
	uint32_t wifiConnectedAtMillis;    // When WiFi connected (for mDNS delay)
	bool mdnsPendingStart;             // mDNS waiting for post-connect delay
};
