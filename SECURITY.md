# Security model

This document describes wincal 0.7.0. Security controls reduce specific risks; they do not certify the application as vulnerability-free.

## Network connections

HTTPS is the default. The native client permits TLS 1.2 and TLS 1.3, validates the server certificate and hostname, and enables certificate revocation checks. It does not offer a certificate-validation bypass. Redirects, cookies, and automatic Windows credential authentication are disabled. URLs with embedded credentials, queries, fragments, or control characters are rejected.

Remote HTTP calendars require an explicit **Allow unencrypted HTTP** choice saved with that connection. HTTP exposes the login and event data to network observers. Only literal `127.0.0.1` and `::1` addresses are exempt from that opt-in; loopback requests bypass proxies. A hostname such as `localhost` does not receive the exemption.

Each DAV request has a 30-second monotonic deadline across asynchronous sending, headers, and body reads, plus a 4 MiB response limit. Deadline expiry cancels the request while retaining callback buffers until WinHTTP finishes closing it. Windows scheduling is not hard real-time. Slow-header and slow-body tests exercise these limits.

## Untrusted calendar data

XML DTDs are prohibited and XML nesting is bounded. iCalendar processing limits content-line length, line count, nesting depth, and event count before excessive allocations can occur. Invalid or incomplete responses do not replace the last successful cache. Consumers validate shared-memory counts, dates, ordering, offsets, lengths, and terminated error strings before copying or rendering an agenda.

Event titles are displayed as text. They cannot select notification actions, launch commands, open URLs, or load remote images. Reminder content is escaped and bounded independently of calendar parsing.

## Storage and credentials

Windows DPAPI protects settings, cached event data, and reminder history for the current Windows user. The encrypted agenda cache includes available event locations and descriptions. The launcher sends bounded agenda content, including these details, to the shell through the private shared-memory mapping so the flyout can display it. Cache and reminder state are bound to the calendar connection. Preference changes preserve the same account's offline cache; changing accounts prevents reuse. Setup reuses saved passwords for the same connection or a calendar explicitly chosen through same-origin discovery for that account. Discovery and multiple-calendar requests stay on the configured scheme, host, and port.

Native data reads reject final-component reparse points and enforce byte limits. Writes use uniquely created staging files and atomic replacement. Parent-directory checks reject unexpected direct reparse points. These are safeguards within a trusted per-user installation directory, not complete protection against a process that can concurrently replace arbitrary ancestor directories.

Native credential temporaries are cleared on scope exit. Managed password strings and other runtime copies cannot be guaranteed to be erased immediately. DPAPI does not protect data from an administrator or an unrestricted process already running as the same Windows user; such a process can also read application memory or replace application files.

## Reminders and privacy

Reminders use validated data retained by the launcher, not commands or event instructions from writable shell IPC. Event titles are hidden by default. Showing titles is an explicit option and can make calendar information visible in Windows notifications, including on the lock screen according to Windows settings.

An encrypted delivery history prevents ordinary restarts and polling from repeating the same event instance. Notifications require a saved delivery mark and are limited to three per minute. If state cannot be saved safely, reminders pause. Windows controls notification permission, sound, and Do Not Disturb. Reminders require the background launcher and an awake, signed-in Windows session; they do not wake a powered-off or sleeping PC. Delivery is best effort, not a guaranteed alarm service.

Offline reminders reflect the last successful synchronization. Changes or cancellations cannot be learned while the server is unreachable. Uninstall stops the launcher, removes its notification registration and shortcut, and removes its encrypted reminder history.

## Distribution and reporting

Release installers are currently unsigned. Published SHA-256 checksums help verify downloaded bytes against the release; they are not an Authenticode publisher signature. The integration depends on Windows internals, and live ARM64 validation remains pending.

Do not include passwords, calendar URLs containing secrets, or private event data in public issues. Use GitHub's private vulnerability reporting where available; otherwise request a private contact channel without posting sensitive details.
