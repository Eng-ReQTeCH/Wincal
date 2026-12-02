# Changelog

## [0.7.0] - 2026-12-03

- Show cached events immediately and check for updates each time the flyout opens. Removed the manual refresh button and last-sync line.

## [0.6.0] - 2026-12-03

### Added

- Show event times and all-day labels in the agenda. Expand an event to see its available location and description.
- Find CalDAV calendars from setup and select up to four collections on one server. Each calendar has its own accent color in the agenda.
- Refresh the selected calendar date from the flyout and see when its data last synced. Failed refreshes retain saved events and display the error.

### Compatibility

- Existing offline caches remain readable. Event details and the sync time appear after a successful refresh.

## [0.5.0] - 2026-11-28

### Added

- Windows reminders for timed events, five minutes before the start by default. Setup controls the lead time, sound, reminder enablement, and whether event titles appear. All-day events do not trigger reminders.
- Private notification content by default, a test-reminder action after installation, encrypted offline event timing, persistent duplicate prevention, and a three-per-minute notification limit.
- Background synchronization while the flyout is closed, so reminders follow event updates. Removed or rescheduled events no longer generate the earlier reminder after a successful sync.

### Security

- HTTPS by default, TLS 1.2/1.3 with certificate and revocation validation, explicit remote HTTP consent, and proxy bypass for literal-loopback connections.
- Bounded response-header/body reception, XML and iCalendar allocation/depth/event limits, and validation of shared agenda snapshots before copying or rendering.
- Reparse-point checks, uniquely created atomic data-file writes, credential-temporary cleanup, and safer encrypted settings updates.
- An explicit security model documenting HTTP, unsigned distribution, same-user compromise, and notification-delivery limitations.

### Compatibility and upgrade

- Read older encrypted settings and migrate existing caches. Reminder preference changes preserve the same connection's offline cache; different accounts remain isolated.
- Remote HTTP connections need an explicit **Allow unencrypted HTTP** choice in setup. Choose **Save settings** to save consent and reminder preferences; **Keep settings** preserves previously saved options.
- Windows notification permissions, Do Not Disturb, and sound settings remain in control. The background launcher must be running and Windows awake; reminders are not a guaranteed wake-up alarm service.

## [0.4.5] - 2026-11-26

### Fixed

- Fixed a 0.4.4 regression where an expanded timed event with identical `DTSTART` and `DTEND` made the entire calendar refresh fail with “The calendar contains an invalid event date or duration.”
- Treat these instantaneous timed events like timed events without an end: display them only on their start date, with normal UTC-to-local conversion and date-window filtering.
- Preserve validation for reversed intervals, malformed timestamps, and invalid all-day end dates; genuine refresh failures still retain saved events and remain visible.

### Validation

- Added regression coverage for UTC and floating-time point events, midnight and query-window boundaries, mixed events within one resource, and multiple CalDAV resources.
- Added a loopback HTTP test exercising the production launcher with an expanded point-event response.
- Verified that the previously failing full-cache query succeeds against the affected live connection, without logging credentials or event contents. The x64 regression suite, native XAML lifecycle tests, HTTP integration, locked-module upgrade/uninstall checks, and ARM64 cross-build also passed.

### Upgrade notes

Run the 0.4.5 installer for your PC's architecture and choose **Keep settings**. The saved connection and event cache carry over. The installer uses a new versioned flyout module and can defer removal of a locked 0.4.4 module.

## [0.4.4] - 2026-11-24

### Fixed

- Correctly mark every occupied date for events that use `DURATION`, including multi-day and week-long events, midnight boundaries, and leap days.
- Calculate UTC event durations before converting to local time, and consistently normalize leap seconds.
- Parse event properties with quoted parameters correctly, including titles with an `ALTREP` URL.
- Reject malformed events and incomplete or failed CalDAV resource responses so an unsuccessful refresh cannot replace saved events with an incomplete agenda.
- Show refresh failures alongside saved events and known-empty dates, making stale cached results visible while retaining offline access.
- Reclaim unaccepted attachment handles, handle delayed callbacks safely, and allow the calendar integration to reconnect after detachment.
- Install a new versioned flyout DLL when upgrading from 0.4.3, while preserving the saved connection and event cache and deferring removal of locked old modules.

### Validation

- Added regression coverage for event parsing, cache publication limits, overlap and truncation, concurrent attachment ownership, and locked-DLL upgrades.
- Passed x64 builds, parser/cache and installer tests, HTTP integration, and registry install/uninstall checks.
- Passed native XAML lifecycle tests covering selection, event markers, concurrent publication, mutex contention, cleanup, and repeated installation in a disposable test host.
- Cross-built the ARM64 installer and native payloads. Live ARM64 validation remains pending.

### Upgrade notes

Run the installer for your PC's architecture and choose **Keep settings**. Your saved calendar connection and event cache carry over. If an older module remains locked by Windows, it can be removed after signing out and back in.

The installers remain unsigned. SHA-256 checksums are available with the release downloads. The integration still depends on Windows' internal Notification Center layout; future Windows updates may require compatibility changes.

## [0.4.3] - 2026-11-17

- Display CalDAV event dots and event titles in the native Windows 11 taskbar calendar.
- Open cached dates immediately and retain access to saved events offline.
- Provide x64 and native ARM64 installers, with saved settings and event-cache migration from Win11CalendarFix.

[0.5.0]: https://github.com/Eng-ReQTeCH/Wincal/compare/v0.4.5...v0.5.0
[0.4.5]: https://github.com/Eng-ReQTeCH/Wincal/compare/v0.4.4...v0.4.5
[0.4.4]: https://github.com/Eng-ReQTeCH/Wincal/compare/v0.4.3...v0.4.4
[0.4.3]: https://github.com/Eng-ReQTeCH/Wincal/releases/tag/v0.4.3
