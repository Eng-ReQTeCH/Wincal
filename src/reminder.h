#pragma once
#include "calendar.h"
#include <filesystem>
#include <map>
#include <functional>
#include <string_view>

inline constexpr wchar_t ReminderAppId[] = L"wincal.Calendar.Reminders";
inline constexpr GUID ReminderActivatorId{0x31919531,0x6065,0x48b8,{0xac,0x45,0x12,0x1a,0xaa,0xbc,0xf0,0x50}};
inline constexpr uint64_t TicksPerSecond = 10000000ULL;
inline constexpr size_t MaxReminderHistory = 512;

std::wstring ReminderId(std::wstring_view identity, uint64_t startUtc);
std::wstring ReminderXml(const TimedEvent& event, const Settings& settings);
bool ShowReminder(const TimedEvent& event, const Settings& settings, std::wstring& error, std::wstring_view appId = ReminderAppId);
void ClearReminderNotifications();
void RemoveReminderNotification(std::wstring_view id);
bool RegisterReminderShortcut(const std::filesystem::path& executable, const std::filesystem::path& shortcut, std::wstring_view appId = ReminderAppId);
bool RemoveReminderShortcut(const std::filesystem::path& executable, const std::filesystem::path& shortcut);
int ConfigureReminderRegistration(bool remove);
int RunReminderActivationServer();

using ReminderHistory = std::map<std::wstring, uint64_t>;
std::vector<TimedEvent> DueReminders(const std::vector<TimedEvent>& events, const Settings& settings,
    uint64_t nowUtc, const ReminderHistory& history);
ReminderHistory LoadReminderHistory(const std::filesystem::path& path, std::wstring_view connection = {});
bool SaveReminderHistory(const std::filesystem::path& path, const ReminderHistory& history, std::wstring_view connection = {});

// Mark before emitting: a restart must not produce a duplicate alarm. If Windows
// rejects delivery, roll back the mark so a later attempt can retry.
bool DeliverReminder(const TimedEvent& event, uint64_t nowUtc, ReminderHistory& history,
    const std::function<bool(const ReminderHistory&)>& save, const std::function<bool()>& show);
