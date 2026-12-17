#pragma once

#include "mealkit/core/Types.h"

#include <string>
#include <vector>

// Workshop: mods shared through the platform (docs/DECISIONS.md 2026-12-17 "Workshop"; docs/MODDING.md "Steam Workshop"). View/app side only.
// Only the Steam backend has one; every other build answers "nothing subscribed" and a publish fails with a reason.
//
// A Workshop item is a folder holding what `<game> --make-mod` writes: `<id>.pak` and `<id>.pak.info`. The game mounts the packs of every subscribed
// and installed item next to the ones in its own mods folder (game::mountGamePacks), so a subscribed mod behaves like an installed one.
//
// These calls work before an online::Service exists (the packs are mounted before the window opens): the first one logs into the platform, and that
// login is shared with Service::init (Steam is initialised once per process). The platform is shut down by Service::shutdown, or by workshopShutdown()
// when no Service was made.
namespace mealkit::online {

enum class WorkshopState : u8 {
    Installed,   // the folder is complete and can be mounted
    Downloading, // subscribed; the platform is still fetching it (it mounts on the next start)
    NeedsUpdate, // an older copy is on disk (it is not mounted until the update has arrived: a half-updated pack would be worse than none)
};

struct WorkshopItem {
    u64 id = 0;
    std::string title;  // empty when the platform hasn't told it yet
    std::string folder; // where the files are (empty unless Installed or NeedsUpdate)
    WorkshopState state = WorkshopState::Installed;
};

// The items this user subscribed to, for this game. Empty without a platform, or when it can't be reached (the log says why).
// Items that are not complete yet are asked to download
std::vector<WorkshopItem> workshopSubscribed();

// What to upload: the folder's `.pak` and `.pak.info` (from --make-mod) become the item's content. updateId 0 makes a new item
struct WorkshopPublish {
    u64 updateId = 0;
    std::string packFile;    // the .pak (its .pak.info beside it comes along)
    std::string title;       // blank: the manifest's title, or its id
    std::string description; // may be blank
    std::string previewFile; // a PNG/JPG shown on the Workshop page; may be blank (a new item needs one on Steam, or it shows a placeholder)
    std::string changeNote;  // shown in the item's change history; may be blank
    bool visible = false;    // false: only the author can see it (Steam "private"), so a first upload can be checked before it goes public
};

enum class WorkshopPublishState : u8 { Idle, Working, Done, Failed };

struct WorkshopPublishResult {
    WorkshopPublishState state = WorkshopPublishState::Idle;
    u64 id = 0;                 // the item (Done)
    std::string error;          // Failed: why, in words
    bool legalAgreement = false; // Done/Failed: the author still has to accept the Workshop terms before it is visible; the item page is at itemUrl
    std::string itemUrl;
};

// Starts an upload; the result changes as Service::update() runs the platform's callbacks (a command-line publish needs a Service for that).
// false and a reason when it can't start (no platform, the pack is missing, one upload is already running)
bool workshopPublish(const WorkshopPublish& what, std::string& error);
const WorkshopPublishResult& workshopPublishResult();

void workshopShutdown(); // logs out of the platform if no Service is using it; safe to call at any time

} // namespace mealkit::online
