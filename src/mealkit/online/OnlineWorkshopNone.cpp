// Workshop in builds without the Steam backend (none, EOS): nothing is subscribed and nothing can be published.
#include "mealkit/online/Workshop.h"

namespace mealkit::online {

namespace {
WorkshopPublishResult g_result;
}

std::vector<WorkshopItem> workshopSubscribed() { return {}; }

bool workshopPublish(const WorkshopPublish&, std::string& error) {
    error = "this build has no Workshop (it needs the Steam backend)";
    return false;
}

const WorkshopPublishResult& workshopPublishResult() { return g_result; }

void workshopShutdown() {}

} // namespace mealkit::online
