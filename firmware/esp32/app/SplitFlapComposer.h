#pragma once

#include <PicoMQTT.h>
#include <ArduinoJson.h>
#include <Arduino.h>

#include "../core/logger.h"
#include "../core/task.h"

class SimpleWebServer; // Forward declaration
class SplitFlap;

class SplitFlapComposer : public Task<SplitFlapComposer>
{
	friend class Task<SplitFlapComposer>; // Allow base Task to invoke protected run()

public:
	SplitFlapComposer(SplitFlap &splitFlap, Logger &logger, const uint8_t task_core = 0);

protected:
	void run();

private:
	SplitFlap &splitFlap;
	Logger &logger;

	void OnHandicapMessage(const char *topic, const char *payload);
	void OnWeatherMessage(const char *topic, const char *payload);
	void OnCustomMessage(const char *topic, const char *payload);
	void OnDisplayMessage(const char *topic, const char *payload);
	void OnStockMessage(const char *topic, const char *payload);

private:
	PicoMQTT::Client _mqttClient;

	// Store the latest values
	String _latestHandicap;
	int _latestTemperature;
	int _latestConditionCode;
	float _latestWindSpeed;
	bool _hasHandicap;
	bool _hasTemperature;

	// Stock data
	float _latestStockPrice;
	bool _latestStockIsUp;
	bool _hasStock;

	// Formatted display strings (6 characters each)
	String _timeString;
	String _stockString;
	String _handicapString;
	String _weatherString;

	// Temporary message state
	String _temporaryMessage;
	time_t _temporaryMessageExpiry;
	bool _hasTemporaryMessage;
	static const unsigned long TEMPORARY_MESSAGE_DURATION = 300; // 5 minutes in seconds

	// Display update throttling to prevent queue overflow
	String _pendingDisplayMessage;
	bool _hasPendingDisplayMessage;
	unsigned long _lastDisplayUpdateMillis;
	static const unsigned long MIN_DISPLAY_UPDATE_INTERVAL_MS = 500; // Min 500ms between updates

	// Time tracking for periodic updates
	int _lastPublishedMinute;

	// Debouncing of composed (time/handicap/stock/weather) updates.
	// Data messages only mark the composed message dirty; it is published on the next
	// minute rollover while the clock is showing, or at most once a minute otherwise.
	bool _composedDirty;
	unsigned long _lastComposedPublishMillis;
	static const unsigned long MAX_COMPOSED_UPDATE_INTERVAL_MS = 60 * 1000;

	// Publish the composed message
	void PublishComposedMessage();
	void RequestComposedUpdate();
	void ProcessDeferredComposedUpdate();
	void PublishTemporaryMessage();
	void ProcessPendingDisplayUpdate();
	void CheckAndUpdateTime();
	void SetPendingDisplayMessage(const String &message);
	char MapConditionCodeToChar(int conditionCode, float windSpeed);
};
