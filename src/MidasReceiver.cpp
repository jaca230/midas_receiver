#include "MidasReceiver.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>

#include "mjson.h"

#define MAX_EVENT_SIZE (10 * 1024 * 1024)

// Initialize the static member variables
MidasReceiver* MidasReceiver::instance = nullptr;
std::mutex MidasReceiver::initMutex;

MidasReceiver::TimedEvent::TimedEvent(const void* data, std::size_t size)
    : timestamp(std::chrono::system_clock::now()),
      steadyTimestamp(std::chrono::steady_clock::now()),
      event(data, size) {}

// Default constructor calls init() with default config
MidasReceiver::MidasReceiver() :
    running(false),
    listeningForEvents(false),
    isInitialized(false)
{
    MidasReceiverConfig defaultConfig{};
    init(defaultConfig, /*fromDefault=*/true); // special flag for default init
}

// Destructor
MidasReceiver::~MidasReceiver() {
    stop();
}

// Get the singleton instance
MidasReceiver& MidasReceiver::getInstance() {
    std::lock_guard<std::mutex> lock(initMutex);

    if (instance == nullptr) {
        instance = new MidasReceiver();
    }
    return *instance;
}

// Initialize receiver with config struct
void MidasReceiver::init(const MidasReceiverConfig& config, bool fromDefault) {
    if (config.maxBufferSize == 0) {
        throw std::invalid_argument("MidasReceiver maxBufferSize must be greater than zero");
    }
    if (config.cmYieldTimeout < 0) {
        throw std::invalid_argument("MidasReceiver cmYieldTimeout cannot be negative");
    }
    // If host or experiment are empty, use environment variables via cm_get_environment
    if (config.host.empty() || config.experiment.empty()) {
        char host_name[HOST_NAME_LENGTH] = {0};
        char expt_name[NAME_LENGTH] = {0};
        cm_get_environment(host_name, sizeof(host_name), expt_name, sizeof(expt_name));
        this->hostName = config.host.empty() ? host_name : config.host;
        this->exptName = config.experiment.empty() ? expt_name : config.experiment;
    } else {
        this->hostName = config.host;
        this->exptName = config.experiment;
    }

    this->bufferName = config.bufferName.empty() ? this->bufferName : config.bufferName;
    this->clientName = config.clientName.empty() ? this->clientName : config.clientName;
    this->eventID = config.eventID;
    this->getAllEvents = config.getAllEvents;
    this->maxBufferSize = config.maxBufferSize;
    this->readCacheSizeBytes = config.readCacheSizeBytes;
    this->cmYieldTimeout = config.cmYieldTimeout;

    // Save the transition registrations for later use when setting up transitions
    this->transitionRegistrations_ = config.transitionRegistrations;

    // Only mark fully initialized if not from default
    if (!fromDefault) {
        isInitialized = true;
    }
}

// Start receiving events
void MidasReceiver::start() {
    if (!running) {
        running = true;
        listeningForEvents = true;
        workerThread = std::thread(&MidasReceiver::run, this);
    }
}

// Stop receiving events
void MidasReceiver::stop() {
    if (running) {
        running = false;
        bufferCV.notify_all();
        if (workerThread.joinable()) {
            workerThread.join();
        }
        cm_disconnect_experiment();
    }
}

// Main worker thread
void MidasReceiver::run() {
    status = cm_connect_experiment(hostName.c_str(), exptName.c_str(), clientName.c_str(), nullptr); // Set status during connection

    if (status != CM_SUCCESS) {
        cm_msg(MERROR, "MidasReceiver::run", "Failed to connect to experiment. Status: %d", status);
        listeningForEvents = false;
        return;
    }

    status = bm_open_buffer(bufferName.c_str(), MAX_EVENT_SIZE * 2, &hBufEvent); // Set status for buffer opening
    if (status != BM_SUCCESS) {
        cm_msg(MERROR, "MidasReceiver::run", "Failed to open buffer. Status: %d", status);
        listeningForEvents = false;
        return;
    }

    status = bm_set_cache_size(hBufEvent, readCacheSizeBytes, 0);
    if (status != BM_SUCCESS) {
        cm_msg(MERROR, "MidasReceiver::run", "Failed to set cache size. Status: %d", status);
        listeningForEvents = false;
        return;
    }

    status = bm_request_event(hBufEvent, (WORD)eventID, TRIGGER_ALL, getAllEvents ? GET_ALL : GET_NONBLOCKING,
                              &requestID, MidasReceiver::processEventCallback);
    if (status != BM_SUCCESS) {
        cm_msg(MERROR, "MidasReceiver::run", "Failed to request event. Status: %d", status);
        listeningForEvents = false;
        return;
    }

    status = cm_msg_register(MidasReceiver::processMessageCallback);
    if (status != CM_SUCCESS) {
        cm_msg(MERROR, "MidasReceiver::run", "Failed to register message callback. Status: %d", status);
        listeningForEvents = false;
        return;
    }

    for (const auto& reg : transitionRegistrations_) {
        status = cm_register_transition(reg.transition, reg.callback ? reg.callback : MidasReceiver::processTransitionCallback, reg.sequence);
        if (status != CM_SUCCESS) {
            cm_msg(MERROR, "MidasReceiver::run",
                   "Failed to register transition callback for %s. Status: %d",
                   cm_transition_name(reg.transition).c_str(),
                   status);
            listeningForEvents = false;
            return;
        }
    }

    while (running && (status != RPC_SHUTDOWN && status != SS_ABORT)) {
        status = cm_yield(cmYieldTimeout);
    }

    bm_close_buffer(hBufEvent);
    listeningForEvents = false;
}


// Static callback: process event
void MidasReceiver::processEventCallback(HNDLE hBuf, HNDLE request_id, EVENT_HEADER* pheader, void* pevent) {
    MidasReceiver& receiver = MidasReceiver::getInstance();
    receiver.processEvent(hBuf, request_id, pheader, pevent);
}

// Static callback: process message
void MidasReceiver::processMessageCallback(HNDLE hBuf, HNDLE id, EVENT_HEADER* pheader, void* message) {
    MidasReceiver& receiver = MidasReceiver::getInstance();
    receiver.processMessage(hBuf, id, pheader, message);
}

// Static callback: process transition
INT MidasReceiver::processTransitionCallback(INT run_number, char* error) {
    MidasReceiver& receiver = MidasReceiver::getInstance();
    return receiver.processTransition(run_number, error);
}

void MidasReceiver::processEvent(HNDLE hBuf, HNDLE request_id, EVENT_HEADER* pheader, void* pevent) {
    int size = pheader->data_size;
    const auto eventBytes = static_cast<std::uint64_t>(size + sizeof(EVENT_HEADER));
    eventsReceived.fetch_add(1, std::memory_order_relaxed);
    bytesReceived.fetch_add(eventBytes, std::memory_order_relaxed);

    auto newTimedEvent =
        std::make_shared<TimedEvent>(pheader, size + sizeof(EVENT_HEADER));

    std::size_t queueDepth = 0;
    bool becameReady = false;
    {
        std::lock_guard<std::mutex> lock(eventBufferMutex);
        if (eventBuffer.size() >= maxBufferSize) {
            eventBuffer.pop_front();
            eventsDropped.fetch_add(1, std::memory_order_relaxed);
        }
        becameReady = eventBuffer.empty();
        eventBuffer.push_back(std::move(newTimedEvent));
        queueDepth = eventBuffer.size();
    }
    auto highWatermark = queueHighWatermark.load(std::memory_order_relaxed);
    while (highWatermark < queueDepth &&
           !queueHighWatermark.compare_exchange_weak(
               highWatermark, queueDepth, std::memory_order_relaxed)) {}
    bufferCV.notify_all();
    if (becameReady) {
        std::function<void()> callback;
        {
            std::lock_guard<std::mutex> lock(eventCallbackMutex);
            callback = eventAvailableCallback;
        }
        if (callback) {
            try {
                callback();
            } catch (const std::exception& error) {
                cm_msg(MERROR, "MidasReceiver::processEvent",
                       "Event-ready callback failed: %s", error.what());
            } catch (...) {
                cm_msg(MERROR, "MidasReceiver::processEvent",
                       "Event-ready callback failed with an unknown exception");
            }
        }
    }
}


// Process message (add to buffer with timestamp)
void MidasReceiver::processMessage(HNDLE hBuf, HNDLE id, EVENT_HEADER* pheader, void* message) {
    TimedMessage timedMessage;
    timedMessage.timestamp = std::chrono::system_clock::now();
    timedMessage.message = message; // Store the message data

    // Lock buffer for thread safety
    {
        std::lock_guard<std::mutex> lock(messageBufferMutex);
        if (messageBuffer.size() >= maxBufferSize) {
            messageBuffer.pop_front(); // Remove oldest message if buffer is full
        }
        messageBuffer.push_back(timedMessage);
    }
}

// Process transition (add to buffer with timestamp)
INT MidasReceiver::processTransition(INT run_number, char* error) {
    TimedTransition timedTransition;
    timedTransition.timestamp = std::chrono::system_clock::now();
    timedTransition.run_number = run_number;
    std::strncpy(timedTransition.error, error, sizeof(timedTransition.error) - 1);

    // Lock buffer for thread safety
    {
        std::lock_guard<std::mutex> lock(transitionBufferMutex);
        if (transitionBuffer.size() >= maxBufferSize) {
            transitionBuffer.pop_front(); // Remove oldest transition if buffer is full
        }
        transitionBuffer.push_back(timedTransition);
    }

    return SUCCESS;
}


std::vector<std::shared_ptr<MidasReceiver::TimedEvent>> MidasReceiver::takeEvents(
    size_t maximumCount) {
    std::vector<std::shared_ptr<TimedEvent>> events;
    if (maximumCount == 0) {
        return events;
    }

    const auto consumedAt = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(eventBufferMutex);
    const auto count = std::min(maximumCount, eventBuffer.size());
    const auto queueDepthAtDequeue = eventBuffer.size();
    events.reserve(count);
    std::uint64_t queueLatency = 0;
    for (size_t index = 0; index < count; ++index) {
        auto event = std::move(eventBuffer.front());
        eventBuffer.pop_front();
        event->dequeuedSteadyTimestamp = consumedAt;
        event->queueDepthAtDequeue = queueDepthAtDequeue;
        queueLatency += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                consumedAt - event->steadyTimestamp).count());
        events.push_back(std::move(event));
    }
    eventsConsumed.fetch_add(count, std::memory_order_relaxed);
    totalQueueLatencyNanoseconds.fetch_add(queueLatency, std::memory_order_relaxed);
    return events;
}

std::vector<std::shared_ptr<MidasReceiver::TimedEvent>> MidasReceiver::waitForEvents(
    size_t maximumCount,
    std::chrono::milliseconds timeout) {
    if (maximumCount == 0) {
        return {};
    }
    {
        std::unique_lock<std::mutex> lock(eventBufferMutex);
        bufferCV.wait_for(lock, timeout, [this] {
            return !running.load(std::memory_order_acquire) || !eventBuffer.empty();
        });
    }
    return takeEvents(maximumCount);
}

void MidasReceiver::setEventAvailableCallback(std::function<void()> callback) {
    std::function<void()> installed;
    {
        std::lock_guard<std::mutex> lock(eventCallbackMutex);
        eventAvailableCallback = std::move(callback);
        installed = eventAvailableCallback;
    }
    if (pendingEventCount() != 0 && installed) {
        installed();
    }
}

size_t MidasReceiver::pendingEventCount() const {
    std::lock_guard<std::mutex> lock(eventBufferMutex);
    return eventBuffer.size();
}

MidasReceiverStatistics MidasReceiver::statistics() const {
    return {
        eventsReceived.load(std::memory_order_relaxed),
        eventsConsumed.load(std::memory_order_relaxed),
        eventsDropped.load(std::memory_order_relaxed),
        bytesReceived.load(std::memory_order_relaxed),
        queueHighWatermark.load(std::memory_order_relaxed),
        pendingEventCount(),
        totalQueueLatencyNanoseconds.load(std::memory_order_relaxed),
    };
}

std::vector<std::shared_ptr<MidasReceiver::TimedEvent>> MidasReceiver::getLatestEvents(size_t n) {
    std::vector<std::shared_ptr<TimedEvent>> events;
    std::lock_guard<std::mutex> lock(eventBufferMutex);

    size_t start = eventBuffer.size() > n ? eventBuffer.size() - n : 0;
    for (size_t i = start; i < eventBuffer.size(); ++i) {
        events.push_back(eventBuffer[i]);
    }
    return events;
}

std::vector<std::shared_ptr<MidasReceiver::TimedEvent>> MidasReceiver::getLatestEvents(size_t n, std::chrono::system_clock::time_point since) {
    std::vector<std::shared_ptr<TimedEvent>> events;
    std::lock_guard<std::mutex> lock(eventBufferMutex);

    std::vector<std::shared_ptr<TimedEvent>> filteredEvents;
    for (auto const& e : eventBuffer) {
        if (e->timestamp > since) {
            filteredEvents.push_back(e);
        }
    }

    size_t start = filteredEvents.size() > n ? filteredEvents.size() - n : 0;
    for (size_t i = start; i < filteredEvents.size(); ++i) {
        events.push_back(filteredEvents[i]);
    }
    return events;
}

std::vector<std::shared_ptr<MidasReceiver::TimedEvent>> MidasReceiver::getLatestEvents(std::chrono::system_clock::time_point since) {
    std::vector<std::shared_ptr<TimedEvent>> events;
    std::lock_guard<std::mutex> lock(eventBufferMutex);

    for (auto it = eventBuffer.begin(); it != eventBuffer.end(); ++it) {
        if ((*it)->timestamp > since) {
            for (; it != eventBuffer.end(); ++it) {
                events.push_back(*it);
            }
            break;
        }
    }
    return events;
}

std::vector<std::shared_ptr<MidasReceiver::TimedEvent>> MidasReceiver::getWholeBuffer() {
    std::vector<std::shared_ptr<TimedEvent>> events;
    std::lock_guard<std::mutex> lock(eventBufferMutex);
    events.insert(events.end(), eventBuffer.begin(), eventBuffer.end());
    return events;
}


// Retrieve all messages (including timestamps)
std::vector<MidasReceiver::TimedMessage> MidasReceiver::getMessageBuffer() {
    std::vector<TimedMessage> messages;
    std::lock_guard<std::mutex> lock(messageBufferMutex); // Ensure thread safety
    messages.insert(messages.end(), messageBuffer.begin(), messageBuffer.end()); // Directly use TimedMessage from the buffer
    return messages;
}

// Retrieve the latest N messages (including timestamps)
std::vector<MidasReceiver::TimedMessage> MidasReceiver::getLatestMessages(size_t n) {
    std::vector<TimedMessage> messages;
    std::lock_guard<std::mutex> lock(messageBufferMutex);

    size_t start = messageBuffer.size() > n ? messageBuffer.size() - n : 0;
    for (size_t i = start; i < messageBuffer.size(); ++i) {
        messages.push_back(messageBuffer[i]); // Directly use the entire TimedMessage from the buffer
    }
    return messages;
}

// Retrieve the latest N messages since a specific timestamp (including timestamps)
std::vector<MidasReceiver::TimedMessage> MidasReceiver::getLatestMessages(size_t n, std::chrono::system_clock::time_point since) {
    std::vector<TimedMessage> messages;
    std::lock_guard<std::mutex> lock(messageBufferMutex);

    // Create a temporary list to store messages that are after the 'since' timestamp
    std::vector<TimedMessage> filteredMessages;

    // Filter messages based on the 'since' timestamp
    for (const auto& timedMessage : messageBuffer) {
        if (timedMessage.timestamp > since) {
            filteredMessages.push_back(timedMessage); // Store the entire TimedMessage (including timestamp)
        }
    }

    // Now return the most recent 'n' messages from the filtered list
    size_t start = filteredMessages.size() > n ? filteredMessages.size() - n : 0;
    for (size_t i = start; i < filteredMessages.size(); ++i) {
        messages.push_back(filteredMessages[i]);
    }

    return messages;
}

// Retrieve messages since a specific timestamp (including timestamps)
std::vector<MidasReceiver::TimedMessage> MidasReceiver::getLatestMessages(std::chrono::system_clock::time_point since) {
    std::vector<TimedMessage> messages;
    std::lock_guard<std::mutex> lock(messageBufferMutex);

    // Iterate through the message buffer starting from the earliest message
    for (auto it = messageBuffer.begin(); it != messageBuffer.end(); ++it) {
        if (it->timestamp > since) {
            // Add all subsequent messages (already in time order) to the result
            for (; it != messageBuffer.end(); ++it) {
                messages.push_back(*it); // Directly use the entire TimedMessage from the buffer
            }
            break; // Exit the loop once we find the first message after the given timestamp
        }
    }
    return messages;
}

// Retrieve all transitions (including timestamps)
std::vector<MidasReceiver::TimedTransition> MidasReceiver::getTransitionBuffer() {
    std::vector<TimedTransition> transitions;
    std::lock_guard<std::mutex> lock(transitionBufferMutex); // Ensure thread safety
    transitions.insert(transitions.end(), transitionBuffer.begin(), transitionBuffer.end()); // Directly use TimedTransition from the buffer
    return transitions;
}

// Retrieve the latest N transitions (including timestamps)
std::vector<MidasReceiver::TimedTransition> MidasReceiver::getLatestTransitions(size_t n) {
    std::vector<TimedTransition> transitions;
    std::lock_guard<std::mutex> lock(transitionBufferMutex);

    size_t start = transitionBuffer.size() > n ? transitionBuffer.size() - n : 0;
    for (size_t i = start; i < transitionBuffer.size(); ++i) {
        transitions.push_back(transitionBuffer[i]); // Directly use the entire TimedTransition from the buffer
    }
    return transitions;
}

// Retrieve the latest N transitions since a specific timestamp (including timestamps)
std::vector<MidasReceiver::TimedTransition> MidasReceiver::getLatestTransitions(size_t n, std::chrono::system_clock::time_point since) {
    std::vector<TimedTransition> transitions;
    std::lock_guard<std::mutex> lock(transitionBufferMutex);

    // Create a temporary list to store transitions that are after the 'since' timestamp
    std::vector<TimedTransition> filteredTransitions;

    // Filter transitions based on the 'since' timestamp
    for (const auto& timedTransition : transitionBuffer) {
        if (timedTransition.timestamp > since) {
            filteredTransitions.push_back(timedTransition); // Store the entire TimedTransition (including timestamp)
        }
    }

    // Now return the most recent 'n' transitions from the filtered list
    size_t start = filteredTransitions.size() > n ? filteredTransitions.size() - n : 0;
    for (size_t i = start; i < filteredTransitions.size(); ++i) {
        transitions.push_back(filteredTransitions[i]);
    }

    return transitions;
}

// Retrieve transitions since a specific timestamp (including timestamps)
std::vector<MidasReceiver::TimedTransition> MidasReceiver::getLatestTransitions(std::chrono::system_clock::time_point since) {
    std::vector<TimedTransition> transitions;
    std::lock_guard<std::mutex> lock(transitionBufferMutex);

    // Iterate through the transition buffer starting from the earliest transition
    for (auto it = transitionBuffer.begin(); it != transitionBuffer.end(); ++it) {
        if (it->timestamp > since) {
            // Add all subsequent transitions (already in time order) to the result
            for (; it != transitionBuffer.end(); ++it) {
                transitions.push_back(*it); // Directly use the entire TimedTransition from the buffer
            }
            break; // Exit the loop once we find the first transition after the given timestamp
        }
    }
    return transitions;
}


std::string MidasReceiver::getOdb(const std::string& path) {
    HNDLE database = 0;
    HNDLE keyHandle = 0;
    if (cm_get_experiment_database(&database, nullptr) != CM_SUCCESS ||
        db_find_key(database, 0, path.c_str(), &keyHandle) != DB_SUCCESS) {
        throw std::runtime_error("Could not open ODB path: " + path);
    }
    KEY key{};
    if (db_get_key(database, keyHandle, &key) != DB_SUCCESS) {
        throw std::runtime_error("Could not read ODB key: " + path);
    }

    // odb::dump() does not escape quoted strings, such as client command lines.
    // Use the same JSON serializer as odbedit, retaining key metadata and case.
    char* buffer = nullptr;
    int capacity = 0;
    int length = 0;
    const auto status = db_copy_json_save(
        database, keyHandle, &buffer, &capacity, &length);
    const std::unique_ptr<char, decltype(&std::free)> owned(buffer, &std::free);
    if (status != DB_SUCCESS || buffer == nullptr) {
        throw std::runtime_error("Could not serialize ODB path: " + path);
    }
    std::string result(buffer);
    // Preserve the existing named wrapper for a requested non-root directory.
    if (key.type == TID_KEY && std::strcmp(key.name, "root") != 0) {
        result = "{\"" + MJsonNode::Encode(key.name) + "\":" + result + "}";
    }
    return result;
}



// Getter for listening state (thread-safe)
bool MidasReceiver::isListeningForEvents() const {
    return listeningForEvents.load(); // Atomic load of the running state
}

// Getter for running state (thread-safe)
bool MidasReceiver::IsRunning() const {
    return running.load();
}

// Getter for is initialized
bool MidasReceiver::IsInitialized() const {
    return isInitialized.load();
}


// Getter for status (thread-safe)
INT MidasReceiver::getStatus() const {
    std::lock_guard<std::mutex> lock(statusMutex); // Locking to ensure thread-safety
    return status;
}
