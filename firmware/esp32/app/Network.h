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
	void checkWiFiHealth();
	void attemptWiFiRecovery();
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
	uint32_t lastHealthCheckMillis;    // Last time we did a health check
	uint32_t lastGatewayPingMillis;    // Last time we pinged the gateway
	uint32_t recoveryAttempts;         // Number of recovery attempts since last stable connection
	bool gatewayReachable;             // Last known gateway ping result
	uint32_t lastPeriodicLogMillis;    // For periodic state logging

	static const uint32_t HEALTH_CHECK_INTERVAL_MS = 30000;        // Check health every 30s
	static const uint32_t GATEWAY_PING_INTERVAL_MS = 60000;        // Ping gateway every 60s
	static const uint32_t SOFT_RECONNECT_TIMEOUT_MS = 30000;       // Try soft reconnect after 30s disconnected
	static const uint32_t HARD_RECONNECT_TIMEOUT_MS = 120000;      // Try hard reconnect after 2 min
	static const uint32_t REBOOT_TIMEOUT_MS = 600000;              // Reboot after 10 min disconnected
	static const uint32_t PERIODIC_LOG_INTERVAL_MS = 300000;       // Log full state every 5 min
	static const uint32_t MDNS_RESTART_DELAY_MS = 2000;            // Wait 2s after connect before mDNS
	uint32_t wifiConnectedAtMillis;    // When WiFi connected (for mDNS delay)
	bool mdnsPendingStart;             // mDNS waiting for post-connect delay
};
