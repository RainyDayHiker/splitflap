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

#include "Network.h"
#include "../splitflap/secrets.h"
#include <ESPmDNS.h>
#include <DNSServer.h>

#define ESP_DRD_USE_LITTLEFS true
#include <ESP_DoubleResetDetector.h>
#include <esp_wifi.h>

// Default to no SSID or PASSWORD but they can be overridden by build options
#ifndef WIFI_SSID
const String wifiSSID = "";
#else
const String wifiSSID = WIFI_SSID;
#endif
#ifndef WIFI_PASSWORD
const String wifiPassword = "";
#else
const String wifiPassword = WIFI_PASSWORD;
#endif

boolean isIp(String str)
{
	for (size_t i = 0; i < str.length(); i++)
	{
		int c = str.charAt(i);
		if (c != '.' && (c < '0' || c > '9'))
			return false;
	}
	return true;
}

DNSServer *dnsServer;
DoubleResetDetector *doubleResetDetector;
uint32_t configModeStartTime = 0;

Network::Network(DisplayTask &display_task, SimpleWebServer &webServer, Logger &logger, const uint8_t task_core)
	: Task("Network", 6144, 1, task_core),
	  displayTask(display_task),
	  webServer(webServer),
	  logger(logger),
	  lastStatusSSID(""),
	  lastWifiStatus(WL_IDLE_STATUS),
	  mdnsStarted(false),
	  lastConnectedMillis(0),
	  disconnectedSinceMillis(0),
	  lastGatewayPingMillis(0),
	  lastRecoveryAttemptMillis(0),
	  recoveryAttempts(0),
	  consecutivePingFailures(0),
	  gatewayUnreachableSinceMillis(0),
	  gatewayReachable(false),
	  lastPeriodicLogMillis(0),
	  gotIpEventCount(0),
	  lastSeenGotIpEventCount(0),
	  wifiConnectedAtMillis(0),
	  mdnsPendingStart(false)
{
	hostNameFQDN = DEVICE_INSTANCE_NAME;
	hostNameFQDN += ".local";
	hostNameFQDN.toLowerCase();

	apHostName = DEVICE_INSTANCE_NAME;
	apHostName += String((long)ESP.getEfuseMac(), HEX);
}

void Network::Setup()
{
	doubleResetDetector = new DoubleResetDetector(5 /* timeout in secs */, 0 /* RTC Memory address*/);

	WiFi.persistent(true);
	WiFi.setAutoReconnect(true);
	WiFi.mode(WIFI_STA);

	// Disable WiFi sleep as it causes glitches on pin 39;
	// see https://github.com/espressif/arduino-esp32/issues/4903#issuecomment-793187707
	WiFi.setSleep(WIFI_PS_NONE);

	// Register for WiFi events to get detailed disconnect reasons
	registerWiFiEvents();

	if (doubleResetDetector->detectDoubleReset())
	{
		// Double reset occurred, start config mode
		// This can be used to force the device into AP mode for configuration even with cached credentials
		logger.log("wifi: Double reset detected");
		ConfigModeStart();
	}
	else
	{
		// check for cached WiFi credentials
		wifi_config_t cachedConfig;
		esp_err_t configResult = esp_wifi_get_config((wifi_interface_t)ESP_IF_WIFI_STA, &cachedConfig);
		if (configResult == ESP_OK && strlen((const char *)cachedConfig.ap.ssid) > 0)
		{
			logger.logf("wifi: cached SSID: %s found, connecting", cachedConfig.ap.ssid);
			WiFi.begin();
		}
		else if (wifiSSID != "" && wifiPassword != "")
		{
			logger.logf("wifi: Attempting to use build provided ssid (%s) and password", wifiSSID.c_str());
			WiFi.begin(wifiSSID.c_str(), wifiPassword.c_str());
		}
		else
		{
			// No creds, so start in AP mode
			ConfigModeStart();
		}
	}

	// mDNS will be started in run() after WiFi connects

	// Register Page Handlers for the WebServer
	// Wifi setup
	webServer.AddHandler("/network/config", std::bind(&Network::HandleConfigPage, this));
	webServer.AddHandler("/network/network_update", std::bind(&Network::UpdateNetworkSettings, this));
	webServer.AddHandler("/network/networks", std::bind(&Network::GetNetworkList, this));

	// Handle the various wifi config landing pages
	webServer.AddHandler("/generate_204", std::bind(&Network::HandleWifiSetup, this));		  // Android wifi portal.
	webServer.AddHandler("/fwlink", std::bind(&Network::HandleWifiSetup, this));			  // Microsoft wifi portal.
	webServer.AddHandler("/hotspot-detect.html", std::bind(&Network::HandleWifiSetup, this)); // Apple wifi portal.

	applyRadioSettings();
}

void Network::applyRadioSettings()
{
	// Disable WiFi sleep as it causes glitches on pin 39;
	// see https://github.com/espressif/arduino-esp32/issues/4903#issuecomment-793187707
	WiFi.setSleep(WIFI_PS_NONE);

	// Current board's wifi antenna seems to be a bit weak, so reduce transmit power slightly to improve stability
	// Could consider adding an external antenna: https://www.youtube.com/watch?v=CFhwLVzeMFA
	// Must be re-applied whenever the radio is restarted (mode change / hard recovery), not just at boot.
	WiFi.setTxPower(WIFI_POWER_11dBm);
}

void Network::run()
{
	while (true)
	{
		doubleResetDetector->loop();

		if (dnsServer)
			dnsServer->processNextRequest();

		uint32_t now = millis();

		// Monitor WiFi state and manage mDNS
		wl_status_t currentStatus = WiFi.status();
		uint32_t gotIpCount = gotIpEventCount;
		if (currentStatus != lastWifiStatus)
		{
			logger.logf("wifi: Status changed: %s -> %s",
						wifiStatusToString(lastWifiStatus),
						wifiStatusToString(currentStatus));

			if (currentStatus == WL_CONNECTED)
				onWiFiConnected(now);
			else if (lastWifiStatus == WL_CONNECTED)
				onWiFiDisconnected(now);
			lastWifiStatus = currentStatus;
		}
		else if (currentStatus == WL_CONNECTED && gotIpCount != lastSeenGotIpEventCount)
		{
			// Disconnect + reconnect completed entirely between two polls; treat it as a fresh connection
			logger.log("wifi: Reconnected between status polls");
			onWiFiConnected(now);
		}
		lastSeenGotIpEventCount = gotIpCount;

		// If we have never been connected (e.g. AP down at boot), start the disconnect clock so recovery still runs
		if (currentStatus != WL_CONNECTED && disconnectedSinceMillis == 0 && !inConfigMode)
			disconnectedSinceMillis = now;

		// Delayed mDNS start after WiFi connects (give DHCP/stack time to stabilize)
		if (mdnsPendingStart && currentStatus == WL_CONNECTED &&
			(now - wifiConnectedAtMillis) >= MDNS_RESTART_DELAY_MS)
		{
			mdnsPendingStart = false;
			restartMDNS();
		}

		// Periodic health checks (only in STA mode, not config/AP mode)
		if (!inConfigMode)
		{
			checkWiFiHealth();
		}

		// Periodic full state log for diagnostics
		if (now - lastPeriodicLogMillis >= PERIODIC_LOG_INTERVAL_MS)
		{
			lastPeriodicLogMillis = now;
			logNetworkState("periodic");
		}

		// Turn off config mode after 10 minutes so that the device isn't in AP mode forever - a reboot will restart it
		if (inConfigMode && (millis() - configModeStartTime > 1000 * 60 * 10))
			ConfigModeStop();

		updateDisplayStatus();

		vTaskDelay(pdMS_TO_TICKS(1000)); // Check WiFi status every second
	}
}

bool Network::HandleCaptivePortal(String serverHostname)
{
	serverHostname.toLowerCase();
	if (!isIp(serverHostname) && serverHostname != hostNameFQDN)
	{
		logger.log("wifi: captive portal redirect to config");
		RedirectToConfig();
		return true;
	}
	return false;
}

void Network::ConfigModeStart()
{
	if (inConfigMode)
		return;

	inConfigMode = true;
	configModeStartTime = millis();

	WiFi.mode(WIFI_AP);
	WiFi.softAP(apHostName.c_str(), AP_PASSWORD);
	logger.logf("wifi: starting AP mode: %s", apHostName.c_str());
	vTaskDelay(pdMS_TO_TICKS(100)); // Pause for it to start

	// Setup DNS to redirect all domains to the AP
	dnsServer = new DNSServer();
	dnsServer->setErrorReplyCode(DNSReplyCode::NoError);
	dnsServer->start(53, "*", WiFi.softAPIP());
}

void Network::ConfigModeStop(String ssid, String password)
{
	if (!inConfigMode)
		return;

	logger.log("wifi: stopping AP mode");
	inConfigMode = false;

	if (dnsServer)
	{
		dnsServer->stop();
		delete dnsServer;
		dnsServer = nullptr;
	}

	WiFi.mode(WIFI_STA);
	if (ssid == "")
		WiFi.begin();
	else
		WiFi.begin(ssid.c_str(), password.c_str());
	applyRadioSettings();
}

void Network::UpdateSSID(String ssid, String password)
{
	attemptingNewSSID = true;
	if (inConfigMode)
		ConfigModeStop(ssid, password);
	else
		WiFi.begin(ssid.c_str(), password.c_str());
}

void Network::RedirectToConfig()
{
	webServer.Redirect(String("http://") + hostNameFQDN + String("/network/config"));
}

void Network::HandleWifiSetup()
{
	/* Returning Success makes Apple happy and think there is a wifi connection - but for now I just want to load the config page on the captive portal */
	// server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
	// server.sendHeader("Pragma", "no-cache");
	// server.sendHeader("Expires", "-1");
	// server.send(200, "text/html", F("<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>"));
	RedirectToConfig();
	return;
}

void Network::HandleConfigPage()
{
	webServer.RespondWithFileOr404("/network/config.html");
}

void Network::UpdateNetworkSettings()
{
	// Called from the Wifi config form to set the new ssid and password
	String ssid = "";
	String pass = "";
	if (webServer.GetRequestArg("ssid", ssid) && webServer.GetRequestArg("pass", pass))
	{
		UpdateSSID(ssid, pass);
		webServer.RespondWithFileOr404("/network/updating.html");
		return;
	}

	// File not found
	webServer.RespondWith404();
}

void Network::GetNetworkList()
{
	String networks = "";
	int numberOfNetworks = WiFi.scanNetworks(false, false);

	if (numberOfNetworks == 0)
	{
		webServer.RespondWithContent(204, "");
		return;
	}

	// Start with all networks
	int indices[numberOfNetworks];
	for (int i = 0; i < numberOfNetworks; i++)
		indices[i] = i;

	// Sort by signal strength
	for (int i = 0; i < numberOfNetworks; i++)
		for (int j = i + 1; j < numberOfNetworks; j++)
			if (WiFi.RSSI(indices[j]) > WiFi.RSSI(indices[i]))
				std::swap(indices[i], indices[j]);

	// Build response list, removing dups
	for (int i = 0; i < numberOfNetworks; i++)
	{
		// Skip this network if we've already seen it
		if (indices[i] == -1)
			continue;
		String ssid = WiFi.SSID(indices[i]);
		for (int j = i + 1; j < numberOfNetworks; j++)
		{
			// If a future network matches this name, skip it.
			if (indices[j] != -1 && ssid == WiFi.SSID(indices[j]))
				indices[j] = -1;
		}
		if (networks != "")
			networks += ",";
		networks += ssid;
	}

	webServer.RespondWithContent(200, networks);
}

void Network::updateDisplayStatus()
{
	String ssid = "WiFi: " + (inConfigMode ? ("AP: " + apHostName) : WiFi.SSID());
	if (!ssid.equals(lastStatusSSID))
	{
		lastStatusSSID = ssid;
		logger.log(ssid.c_str());
		displayTask.setMessage(1, ssid.c_str());
	}
}

void Network::ensureMDNS()
{
	if (!mdnsStarted && WiFi.status() == WL_CONNECTED && !inConfigMode)
	{
		if (MDNS.begin(DEVICE_INSTANCE_NAME))
		{
			MDNS.addService("http", "tcp", 80);
			mdnsStarted = true;
			logger.logf("mDNS: Started as %s.local", DEVICE_INSTANCE_NAME);
		}
		else
		{
			logger.log("mDNS: Failed to start");
		}
	}
}

void Network::stopMDNS()
{
	if (mdnsStarted)
	{
		MDNS.end();
		mdnsStarted = false;
		logger.log("mDNS: Stopped");
	}
}

void Network::restartMDNS()
{
	stopMDNS();
	if (WiFi.status() == WL_CONNECTED && !inConfigMode)
	{
		if (MDNS.begin(DEVICE_INSTANCE_NAME))
		{
			MDNS.addService("http", "tcp", 80);
			mdnsStarted = true;
			logger.logf("mDNS: (Re)started as %s.local", DEVICE_INSTANCE_NAME);
		}
		else
		{
			logger.log("mDNS: Failed to (re)start");
		}
	}
}

void Network::registerWiFiEvents()
{
	WiFi.onEvent([this](WiFiEvent_t event, WiFiEventInfo_t info)
				 {
		switch (event)
		{
		case ARDUINO_EVENT_WIFI_STA_CONNECTED:
			logger.logf("wifi-event: STA connected to AP (channel: %d)", info.wifi_sta_connected.channel);
			break;
		case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
		{
			uint8_t reason = info.wifi_sta_disconnected.reason;
			logger.logf("wifi-event: STA disconnected, reason: %d (%s)",
						reason, wifiEventToString(event));
			// Log specific common reasons
			switch (reason)
			{
			case 2:  logger.log("  -> WIFI_REASON_AUTH_EXPIRE"); break;
			case 4:  logger.log("  -> WIFI_REASON_ASSOC_EXPIRE (AP dropped us - possible AP reboot or range issue)"); break;
			case 6:  logger.log("  -> WIFI_REASON_NOT_AUTHED"); break;
			case 7:  logger.log("  -> WIFI_REASON_NOT_ASSOCED"); break;
			case 8:  logger.log("  -> WIFI_REASON_ASSOC_LEAVE (we left voluntarily)"); break;
			case 15: logger.log("  -> WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT"); break;
			case 200: logger.log("  -> WIFI_REASON_BEACON_TIMEOUT (AP not heard - possible range/interference)"); break;
			case 201: logger.log("  -> WIFI_REASON_NO_AP_FOUND"); break;
			case 202: logger.log("  -> WIFI_REASON_AUTH_FAIL"); break;
			case 203: logger.log("  -> WIFI_REASON_ASSOC_FAIL"); break;
			case 204: logger.log("  -> WIFI_REASON_HANDSHAKE_TIMEOUT"); break;
			case 205: logger.log("  -> WIFI_REASON_CONNECTION_FAIL"); break;
			default: logger.logf("  -> reason code %d (see esp_wifi_types.h)", reason); break;
			}
			break;
		}
		case ARDUINO_EVENT_WIFI_STA_GOT_IP:
			gotIpEventCount = gotIpEventCount + 1;
			logger.logf("wifi-event: Got IP: %s, gateway: %s",
						WiFi.localIP().toString().c_str(),
						WiFi.gatewayIP().toString().c_str());
			break;
		case ARDUINO_EVENT_WIFI_STA_LOST_IP:
			logger.log("wifi-event: Lost IP address!");
			break;
		default:
			break;
		} });
}

void Network::onWiFiConnected(uint32_t now)
{
	logger.logf("wifi: Connected to %s, IP: %s, RSSI: %d dBm",
				WiFi.SSID().c_str(),
				WiFi.localIP().toString().c_str(),
				WiFi.RSSI());
	wifiConnectedAtMillis = now;
	mdnsPendingStart = true; // Delay mDNS (re)start
	lastConnectedMillis = now;
	disconnectedSinceMillis = 0;
	consecutivePingFailures = 0;
	lastGatewayPingMillis = now; // First gateway check one interval after connecting
	// recoveryAttempts and gatewayUnreachableSinceMillis are intentionally NOT reset here: a link that
	// re-associates but still can't reach the gateway must keep escalating. They reset on a successful ping.
}

void Network::onWiFiDisconnected(uint32_t now)
{
	logger.logf("wifi: Disconnected (was connected for %lu ms)", now - lastConnectedMillis);
	disconnectedSinceMillis = now;
	stopMDNS();
	mdnsPendingStart = false;
}

void Network::checkWiFiHealth()
{
	uint32_t now = millis();
	wl_status_t status = WiFi.status();

	if (status == WL_CONNECTED)
	{
		// WiFi says connected - verify with a gateway ping. Re-check sooner after a failure.
		uint32_t interval = consecutivePingFailures > 0 ? GATEWAY_PING_RETRY_INTERVAL_MS : GATEWAY_PING_INTERVAL_MS;
		if (now - lastGatewayPingMillis < interval)
			return;

		bool reachable = pingGateway(); // Blocks ~3s
		now = millis();
		lastGatewayPingMillis = now;

		if (reachable)
		{
			if (!gatewayReachable || consecutivePingFailures > 0)
				logger.logf("wifi-health: Gateway reachable (after %lu failed pings)", consecutivePingFailures);
			gatewayReachable = true;
			consecutivePingFailures = 0;
			gatewayUnreachableSinceMillis = 0;
			lastConnectedMillis = now;
			recoveryAttempts = 0;
		}
		else
		{
			consecutivePingFailures++;
			gatewayReachable = false;
			if (gatewayUnreachableSinceMillis == 0)
				gatewayUnreachableSinceMillis = now;

			logger.logf("wifi-health: Gateway ping failed (%lu in a row, RSSI: %d dBm)",
						consecutivePingFailures, WiFi.RSSI());

			if (now - gatewayUnreachableSinceMillis > REBOOT_TIMEOUT_MS)
			{
				rebootForRecovery("gateway unreachable too long");
			}
			else if (consecutivePingFailures >= PING_FAILURES_BEFORE_RECOVERY)
			{
				logger.log("wifi-health: Gateway unreachable - possible zombie connection, forcing reconnect");
				consecutivePingFailures = 0;
				attemptWiFiRecovery();
			}
		}

		int rssi = WiFi.RSSI();
		if (rssi > 0)
			logger.logf("wifi-health: Invalid RSSI: %d - connection may be stale", rssi);
		else if (rssi < -80)
			logger.logf("wifi-health: Weak signal: %d dBm", rssi);
		return;
	}

	if (inConfigMode || disconnectedSinceMillis == 0)
		return;

	// WiFi is disconnected. Give the framework's auto-reconnect a head start, then retry
	// ourselves every RECOVERY_RETRY_INTERVAL_MS (soft first, then hard), then reboot.
	uint32_t disconnectedFor = now - disconnectedSinceMillis;

	if (disconnectedFor > REBOOT_TIMEOUT_MS)
	{
		rebootForRecovery("disconnected too long");
	}
	else if (disconnectedFor > SOFT_RECONNECT_TIMEOUT_MS &&
			 now - lastRecoveryAttemptMillis >= RECOVERY_RETRY_INTERVAL_MS)
	{
		logger.logf("wifi-health: Disconnected for %lu ms (status %s)",
					disconnectedFor, wifiStatusToString(status));
		attemptWiFiRecovery();
	}
}

void Network::attemptWiFiRecovery()
{
	recoveryAttempts++;
	lastRecoveryAttemptMillis = millis();
	logger.logf("wifi-recovery: Attempt %lu", recoveryAttempts);
	logNetworkState("recovery");

	if (recoveryAttempts <= SOFT_RECOVERY_ATTEMPTS)
	{
		// Soft recovery: drop the association and reconnect with the same radio state
		logger.log("wifi-recovery: Soft reconnect (WiFi.reconnect)");
		if (!WiFi.reconnect())
			logger.log("wifi-recovery: WiFi.reconnect() returned failure");
	}
	else
	{
		// Hard recovery: turn the STA radio off and back on, then reconnect with stored credentials
		logger.log("wifi-recovery: Hard reconnect (radio off/on + begin)");
		WiFi.disconnect(true); // true = turn the STA radio off (credentials are kept)
		vTaskDelay(pdMS_TO_TICKS(1000));
		WiFi.mode(WIFI_STA);
		WiFi.begin(); // Reconnect using stored credentials
		applyRadioSettings();
	}
}

void Network::rebootForRecovery(const char *reason)
{
	logger.logf("wifi-health: Rebooting to recover network (%s, %lu recovery attempts)", reason, recoveryAttempts);
	logNetworkState("reboot");
	vTaskDelay(pdMS_TO_TICKS(2000)); // Give the serial task time to flush logs
	ESP.restart();
}

bool Network::pingGateway()
{
	IPAddress gw = WiFi.gatewayIP();
	if (gw == IPAddress(0, 0, 0, 0))
	{
		logger.log("wifi-health: No gateway IP to ping");
		return false;
	}

	// Use ESP-IDF ping API
	esp_ping_config_t ping_config = ESP_PING_DEFAULT_CONFIG();
	ping_config.target_addr.u_addr.ip4.addr = gw;
	ping_config.target_addr.type = ESP_IPADDR_TYPE_V4;
	ping_config.count = 1;
	ping_config.timeout_ms = 2000;
	ping_config.interval_ms = 1000;

	volatile bool done = false;
	volatile bool success = false;

	esp_ping_callbacks_t cbs = {};
	cbs.cb_args = (void *)&success;
	cbs.on_ping_success = [](esp_ping_handle_t hdl, void *args)
	{
		*(volatile bool *)args = true;
	};
	cbs.on_ping_end = [](esp_ping_handle_t hdl, void *args)
	{
		// Nothing needed - we check success flag after
	};

	esp_ping_handle_t ping;
	esp_err_t err = esp_ping_new_session(&ping_config, &cbs, &ping);
	if (err != ESP_OK)
	{
		logger.logf("wifi-health: Ping session create failed: %d", err);
		return false;
	}

	esp_ping_start(ping);
	// Wait for ping to complete (max timeout + margin)
	vTaskDelay(pdMS_TO_TICKS(3000));
	esp_ping_stop(ping);
	esp_ping_delete_session(ping);

	return success;
}

void Network::logNetworkState(const char *context)
{
	uint32_t now = millis();
	logger.logf("wifi-state [%s]: status=%s, RSSI=%d, IP=%s, GW=%s, uptime=%lu ms, freeHeap=%lu",
				context,
				wifiStatusToString(WiFi.status()),
				WiFi.RSSI(),
				WiFi.localIP().toString().c_str(),
				WiFi.gatewayIP().toString().c_str(),
				now,
				(unsigned long)ESP.getFreeHeap());
	logger.logf("wifi-state [%s]: mDNS=%s, gatewayReachable=%s, recoveryAttempts=%lu, disconnectedSince=%lu",
				context,
				mdnsStarted ? "running" : "stopped",
				gatewayReachable ? "yes" : "no",
				recoveryAttempts,
				disconnectedSinceMillis > 0 ? now - disconnectedSinceMillis : 0);
}

const char *Network::wifiStatusToString(wl_status_t status)
{
	switch (status)
	{
	case WL_IDLE_STATUS:
		return "IDLE";
	case WL_NO_SSID_AVAIL:
		return "NO_SSID";
	case WL_SCAN_COMPLETED:
		return "SCAN_DONE";
	case WL_CONNECTED:
		return "CONNECTED";
	case WL_CONNECT_FAILED:
		return "CONNECT_FAILED";
	case WL_CONNECTION_LOST:
		return "CONNECTION_LOST";
	case WL_DISCONNECTED:
		return "DISCONNECTED";
	default:
		return "UNKNOWN";
	}
}

const char *Network::wifiEventToString(WiFiEvent_t event)
{
	switch (event)
	{
	case ARDUINO_EVENT_WIFI_STA_CONNECTED:
		return "STA_CONNECTED";
	case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
		return "STA_DISCONNECTED";
	case ARDUINO_EVENT_WIFI_STA_GOT_IP:
		return "GOT_IP";
	case ARDUINO_EVENT_WIFI_STA_LOST_IP:
		return "LOST_IP";
	default:
		return "OTHER";
	}
}
