# Privacy Policy

**Short version: TalQ collects no personal data about you. There is no
telemetry, no analytics, and no crash reporting. Nothing about your usage is
sent to the TalQ developers.**

TalQ is a desktop client for [Nextcloud Talk](https://nextcloud.com/talk/). It
is a tool you point at a server you (or your organization) control. The
developers of TalQ do not operate a backend service for it and do not receive
your messages, calls, contacts, account details, or usage statistics.

## What data TalQ handles, and where it goes

- **Your Nextcloud server.** TalQ connects only to the Nextcloud server address
  you enter at sign-in. With several accounts (1.15 and newer) that is each account's
  own server: TalQ stays signed in to all of them, and none is told about the others.
  A sign-in and what belongs to an account go only to that account's server. Your messages, calls, files, and account information are
  exchanged with **that server**, and are governed by **that server's** privacy
  policy and your agreement with whoever operates it — not by TalQ. The TalQ
  developers never see this traffic.

- **Link previews.** When a message contains a web address, TalQ asks **your
  Nextcloud server** (its built-in link-preview service, the one Talk's own web
  client uses) for the page's title, description and picture, and shows them
  under the message. The linked site is contacted by your server, not by your
  computer, so it does not see your IP address; the address itself goes to your
  server for this, like the message it came in. Nothing goes to the TalQ
  developers. Turn it off in **Settings → Link previews**.

- **Chat-list folders.** The folders you make in the chat list are kept per
  account in a small file in TalQ's data folder **on your computer**. Nothing
  about them leaves your computer unless you turn on folder sync (below), which
  is off by default.

- **Folder sync (off by default).** With **Settings → Keep my folders in sync**
  on, TalQ also keeps your folders in one small hidden file, `.talq-folders.json`,
  at the top of **your own Nextcloud Files**, over the connection and sign-in it
  already uses. The file holds only the folders: their names, their order, which
  chats are in each (by room code, never a chat's name or messages) and whether
  each folder, and the "Other" section, is open or closed. It is never sent to the
  TalQ developers or anyone else.
  While sync is on, TalQ reads the file now and then (about every ten minutes,
  also from the tray) and writes it when your folders change. Before it syncs on
  a computer, and again whenever that check has to be repeated, TalQ makes a tiny
  test file (`.talq-folders.probe-` and a random ending, holding only `{}`) to
  check that your server can store the file safely, and normally deletes it
  right away; if the check is interrupted (sync turned off, signed out, TalQ
  closed, or the sign-in refused) or the deletion fails, it can stay. Your
  server's trash or file versions may keep copies of either file. On your
  computer, sync keeps a note of the last state it synced, a marker that the
  check passed, and one copy of your folders file from just before a sync last
  removed anything. Turning sync off stops syncing and leaves the file in your
  Files; to remove it, turn sync off on every computer, then delete
  `.talq-folders.json` in your Files (show hidden files first).

- **Settings sync (off by default).** With **Settings → Keep my settings in
  sync** on, TalQ keeps some of your settings in one small hidden file,
  `.talq-settings.json`, at the top of **your own Nextcloud Files**, next to the
  folders file, over the connection and sign-in it already uses, so that your
  other computers and phones with the same switch on can use them. The file
  holds only these: your theme, chat background, conversation list order and
  filter, how the chat list and topics are shown, message sound, call ringtone,
  "Count muted chats and topics", call background, how several accounts are shown
  (column, menu or one list; not which accounts you have), and the public sticker sets
  you added or removed (their short names), each with the time it was last changed and a random id that TalQ
  made for this computer, used only to tell its changes from other devices' in
  that one file. The id is not made from anything about your computer, your
  account or you, and it is made new whenever sync is turned on again, you sign
  in again or you change accounts, so the same id never appears in the files of
  two accounts. A sound picked on a phone from the phone's own sounds is written
  only as "custom", never by its name. The file is never sent to the TalQ developers
  or anyone else. While sync is on, TalQ reads the file when you come back to it
  and every ten minutes while one of its windows is active, and writes it after
  you change one of those settings. On your computer, sync keeps that random id
  and a note of what it last agreed with the file, both for that account only.
  With several accounts only the first one's Files are used.
  Turning sync off, or signing out, stops syncing and leaves the file in your
  Files; the random id and the note on your computer go. Your server's trash
  or file versions may keep copies of the file. To remove it, turn sync off on
  every computer and phone, then delete `.talq-settings.json` in your Files (show hidden files first).

- **Stickers.** The sets that come with TalQ are part of the app. After sign-in, and when you open the stickers, TalQ asks your own server whether
  it offers sets of its own. When a sticker of a set you do not have arrives, TalQ looks for that set on your
  server and then in the public collection
  (`https://raw.githubusercontent.com/kalinbogatzevski/talq-stickers/`), and keeps it on your computer. The second is
  an anonymous request: it carries no account data, but it names the set. The window with all stickers asks the public
  collection for its list, and for the sets you look at or search in, in the same way, only while you use it. GitHub (the host) may log standard
  connection metadata such as your IP address. TalQ never loads a sticker from an address in a message.

- **Update check.** TalQ periodically asks GitHub whether a newer version exists
  by fetching a public release manifest from
  `https://api.github.com/repos/kalinbogatzevski/talq-desktop`. This is an
  anonymous request: TalQ sends no identifying information. As with any web
  request, GitHub (the host) may log standard connection metadata such as your
  IP address and a generic application user-agent; this is handled under
  [GitHub's privacy statement](https://docs.github.com/site-policy/privacy-policies/github-general-privacy-statement),
  and the TalQ developers receive none of it. With an organisation set up that offers its own update server, TalQ
  asks that server, just as anonymously, only when GitHub cannot be used.

- **Reporting a message.** "Report" in a message's menu writes an e-mail to the
  developer of TalQ in **your own mail program**: the reason you picked, who
  wrote the message and when, its link, and, unless you leave them out, its text
  and the name of a file shared with it.
  TalQ sends nothing itself; nothing leaves your computer until you send that
  e-mail, and you can change it first. The developer then has what you sent, and
  your e-mail address, and uses them only to deal with the report.

- **List of calls.** TalQ reads your calls from the call notices in your chats on your own Nextcloud server and keeps
  the last 200 on your computer: which conversation, when, how it went and how long, without names. Reading them marks
  nothing as read. Signing out removes the list.

- **On-device only.** Your login credentials / session token, your settings, any
  cached chat history and avatars, and the local debug log (`talq_debug.log`)
  are stored **on your computer**. They are never uploaded by TalQ (the
  exceptions are opt-in, and go only to your own Nextcloud Files: your chat-list
  folders when you turn on folder sync, and the settings listed above when
  you turn on settings sync). The app password your server gave TalQ is kept in the
  Windows Credential Manager, one for each account. The optional
  "Collect diagnostics" feature writes a `.txt` file locally for you to inspect
  or share manually — TalQ does not transmit it anywhere on its own.

## Signing out

Signing out of an account deletes its sign-in, its messages that were not sent yet and its
list of calls from this computer, and from 1.15.1 on its saved messages too. (Up to 1.15.1
the list of calls stays when the account you remove is not the one on screen.) The other
accounts stay as they are. Your chat-list folders, which topics
you hid and the settings of the app itself stay, and so does everything on your server.
To be sure that TalQ's access is gone there as well, remove it under *Security, Devices &
sessions* in your Nextcloud.

## What TalQ does NOT do

- No analytics, telemetry, or usage tracking.
- No advertising or third-party trackers.
- No automatic crash/error reporting to the developers.
- No selling or sharing of any data (there is none to sell or share).

## Organisation mode

An organisation may set TalQ up for its users: its own Nextcloud server
endpoints and branding are applied from an organisation code. That is the
**same open-source application**, differing only in that configuration. It
collects no additional data for the developers; the same statements above apply.

Data you exchange with the Nextcloud server you connect to is governed by that
server operator's own privacy terms, not by this policy — which covers the
application itself. If you received TalQ from an organisation rather than from
this repository, ask them for their server-side terms.

## Changes

If TalQ ever adds a feature that transmits data to the developers (for example,
opt-in crash reporting), this document will be updated before that feature
ships, and any such collection will be opt-in.

## Contact

Questions: open an issue at
<https://github.com/kalinbogatzevski/talq-desktop/issues>.
