#ifndef MIDAS_RECEIVER_H
#define MIDAS_RECEIVER_H

#include <thread>
#include <atomic>
#include <deque>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <string>
#include <chrono>
#include <memory>
#include <cstdint>
#include "midas.h"
#include "midasio.h"

struct TransitionRegistration {
    int transition;
    int sequence;
    // Optional owner-specific transition handler; omitted preserves legacy behavior.
    INT (*callback)(INT, char*) = nullptr;
};

struct MidasReceiverConfig {
    std::string host = "";
    std::string experiment = "";
    std::string bufferName = "SYSTEM";
    std::string clientName = "Event Receiver";
    int eventID = EVENTID_ALL;
    bool getAllEvents = true;
    size_t maxBufferSize = 1000;
    size_t readCacheSizeBytes = 100000;
    int cmYieldTimeout = 300;
    std::vector<TransitionRegistration> transitionRegistrations {
        {TR_START, 100},
        {TR_STOP, 900},
        {TR_PAUSE, 100},
        {TR_RESUME, 100},
        {TR_STARTABORT, 500}
    };
};

struct MidasReceiverStatistics {
    std::uint64_t eventsReceived = 0;
    std::uint64_t eventsConsumed = 0;
    std::uint64_t eventsDropped = 0;
    std::uint64_t bytesReceived = 0;
    std::uint64_t queueHighWatermark = 0;
    std::uint64_t queueDepth = 0;
    std::uint64_t totalQueueLatencyNanoseconds = 0;
};

class MidasReceiver {
public:
    struct TimedEvent {
        TimedEvent(const void* data, std::size_t size);

        std::chrono::system_clock::time_point timestamp;
        std::chrono::steady_clock::time_point steadyTimestamp;
        std::chrono::steady_clock::time_point dequeuedSteadyTimestamp;
        std::size_t queueDepthAtDequeue = 0;
        TMEvent event;
    };

    struct TimedMessage {
        std::chrono::system_clock::time_point timestamp;
        void* message;
    };

    struct TimedTransition {
        std::chrono::system_clock::time_point timestamp;
        INT run_number;
        char error[256];
    };

    static MidasReceiver& getInstance();

    void init(const MidasReceiverConfig& config, bool fromDefault = false);
    void start();
    void stop();

    // Removes and returns the oldest unread events. Unlike getLatestEvents(),
    // this API gives every queued event to exactly one consumer.
    std::vector<std::shared_ptr<TimedEvent>> takeEvents(size_t maximumCount);
    std::vector<std::shared_ptr<TimedEvent>> waitForEvents(
        size_t maximumCount,
        std::chrono::milliseconds timeout);
    size_t pendingEventCount() const;
    MidasReceiverStatistics statistics() const;
    void setEventAvailableCallback(std::function<void()> callback);

    std::vector<std::shared_ptr<TimedEvent>> getWholeBuffer();
    std::vector<std::shared_ptr<TimedEvent>> getLatestEvents(size_t n);
    std::vector<std::shared_ptr<TimedEvent>> getLatestEvents(std::chrono::system_clock::time_point since);
    std::vector<std::shared_ptr<TimedEvent>> getLatestEvents(size_t n, std::chrono::system_clock::time_point since);

    std::vector<TimedMessage> getMessageBuffer();
    std::vector<TimedMessage> getLatestMessages(size_t n);
    std::vector<TimedMessage> getLatestMessages(std::chrono::system_clock::time_point since);
    std::vector<TimedMessage> getLatestMessages(size_t n, std::chrono::system_clock::time_point since);

    std::vector<TimedTransition> getTransitionBuffer();
    std::vector<TimedTransition> getLatestTransitions(size_t n);
    std::vector<TimedTransition> getLatestTransitions(std::chrono::system_clock::time_point since);
    std::vector<TimedTransition> getLatestTransitions(size_t n, std::chrono::system_clock::time_point since);

    std::string getOdb(const std::string& path = "/");

    INT getStatus() const;
    bool isListeningForEvents() const;
    bool IsRunning() const;
    bool IsInitialized() const;

private:
    MidasReceiver();
    ~MidasReceiver();

    static void processEventCallback(HNDLE, HNDLE, EVENT_HEADER*, void*);
    static void processMessageCallback(HNDLE, HNDLE, EVENT_HEADER*, void*);
    static INT  processTransitionCallback(INT, char*);

    void run();
    void processEvent(HNDLE, HNDLE, EVENT_HEADER*, void*);
    void processMessage(HNDLE, HNDLE, EVENT_HEADER*, void*);
    INT  processTransition(INT, char*);

    std::string hostName, exptName, bufferName, clientName;
    int eventID;
    bool getAllEvents;
    size_t maxBufferSize;
    size_t readCacheSizeBytes;
    int cmYieldTimeout;

    HNDLE hBufEvent;
    INT requestID;


    std::atomic<std::uint64_t> eventsReceived{0};
    std::atomic<std::uint64_t> eventsConsumed{0};
    std::atomic<std::uint64_t> eventsDropped{0};
    std::atomic<std::uint64_t> bytesReceived{0};
    std::atomic<std::uint64_t> queueHighWatermark{0};
    std::atomic<std::uint64_t> totalQueueLatencyNanoseconds{0};

    std::deque<std::shared_ptr<TimedEvent>> eventBuffer;
    std::deque<TimedMessage> messageBuffer;
    std::deque<TimedTransition> transitionBuffer;

    mutable std::mutex eventBufferMutex;
    mutable std::mutex eventCallbackMutex;
    std::mutex messageBufferMutex, transitionBufferMutex;
    std::condition_variable bufferCV;
    std::function<void()> eventAvailableCallback;

    std::thread workerThread;
    std::atomic<bool> running;
    std::atomic<bool> listeningForEvents;
    std::atomic<bool> isInitialized;

    std::vector<TransitionRegistration> transitionRegistrations_;

    static MidasReceiver* instance;
    static std::mutex initMutex;

    mutable std::mutex statusMutex;
    INT status;
};

#endif
