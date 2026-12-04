/**
 * EventBus.cpp — Implementation of the publish/subscribe bus.
 * See: docs/FIRMWARE_DESIGN.md §3
 */
#include "EventBus.h"
#include "src/utils/logger.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace EventBus {

struct Subscription {
  SubscriptionId id;
  EventTopic topic;
  Subscriber callback;
  bool active;
};

static std::vector<Subscription> s_subscriptions;
static SubscriptionId s_nextId = 1;
static SemaphoreHandle_t s_mutex = nullptr;

static void ensureMutex() {
  if (s_mutex == nullptr) {
    s_mutex = xSemaphoreCreateMutex();
  }
}

SubscriptionId subscribe(EventTopic topic, Subscriber sub) {
  ensureMutex();
  xSemaphoreTake(s_mutex, portMAX_DELAY);

  SubscriptionId id = s_nextId++;
  s_subscriptions.push_back({id, topic, std::move(sub), true});

  xSemaphoreGive(s_mutex);
  LOG_D(LOG_TAG_BUS, "subscribed id=%u topic=%d", (unsigned)id, (int)topic);
  return id;
}

void unsubscribe(SubscriptionId id) {
  ensureMutex();
  xSemaphoreTake(s_mutex, portMAX_DELAY);

  for (auto &s : s_subscriptions) {
    if (s.id == id) {
      s.active = false;
    }
  }

  xSemaphoreGive(s_mutex);
  LOG_D(LOG_TAG_BUS, "unsubscribed id=%u", (unsigned)id);
}

void publish(EventTopic topic, const void *payload) {
  ensureMutex();
  xSemaphoreTake(s_mutex, portMAX_DELAY);

  // Copy active subscribers for this topic to avoid holding the mutex
  // during callback execution.
  std::vector<Subscriber> toCall;
  for (const auto &s : s_subscriptions) {
    if (s.active && s.topic == topic) {
      toCall.push_back(s.callback);
    }
  }

  // Clean up inactive subscriptions
  s_subscriptions.erase(
    std::remove_if(s_subscriptions.begin(), s_subscriptions.end(),
      [](const Subscription &s) { return !s.active; }),
    s_subscriptions.end());

  xSemaphoreGive(s_mutex);

  // Dispatch outside the mutex
  for (const auto &cb : toCall) {
    cb(payload);
  }

  LOG_D(LOG_TAG_BUS, "published topic=%d to %u subscribers",
    (int)topic, (unsigned)toCall.size());
}

void dispatch() {
  // Currently a no-op — events are dispatched synchronously in publish().
  // Reserved for future queue-based dispatch if needed.
}

}  // namespace EventBus
