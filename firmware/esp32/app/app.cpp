#include "app.h"
#include "LocalTime.h"
#include "../core/semaphore_guard.h"

App::App(SplitflapTask &splitflapTask, DisplayTask &displayTask, Logger &logger) : simpleWebServer(logger),
																				   network(displayTask, simpleWebServer, logger),
																				   config(simpleWebServer, logger),
																				   splitFlap(splitflapTask, logger),
																				   splitFlapComposer(splitFlap, logger, 1) // Run on CPU 1 to avoid IDLE0 starvation
{
	logBufferMutex_ = xSemaphoreCreateMutex();
	assert(logBufferMutex_ != NULL);
}

void App::begin()
{
	config.Setup();

	LocalTime::setupTime(config.GetTimeZone());

	network.Setup();

	simpleWebServer.Start(std::bind(&Network::HandleCaptivePortal, &network, std::placeholders::_1));
	simpleWebServer.begin();

	network.begin();

	config.begin();

	splitFlap.begin();

	splitFlapComposer.begin();

	registerHandlers();
}

void App::registerHandlers()
{
	// /logs endpoint
	simpleWebServer.AddHandler("/logs", [this]()
							   {
		std::vector<std::string> logs = getRecentLogs();
		String json = "[";
		for (size_t i = 0; i < logs.size(); ++i)
		{
			// Escape quotes and backslashes for JSON
			String logStr = String(logs[i].c_str());
			logStr.replace("\\", "\\\\");
			logStr.replace("\"", "\\\"");
			json += "\"" + logStr + "\"";
			if (i < logs.size() - 1)
				json += ",";
		}
		json += "]";
		simpleWebServer.RespondWithContent(200, json); });

	// SplitFlap related endpoints
	splitFlap.registerHandlers(simpleWebServer);
}

void App::onLog(const std::string &msg)
{
	SemaphoreGuard lock(logBufferMutex_);
	if (logBuffer_.size() >= LOG_BUFFER_SIZE)
	{
		logBuffer_.pop_front();
	}
	logBuffer_.push_back(msg);
}

std::vector<std::string> App::getRecentLogs() const
{
	SemaphoreGuard lock(logBufferMutex_);
	return std::vector<std::string>(logBuffer_.begin(), logBuffer_.end());
}
