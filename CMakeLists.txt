cmake_minimum_required(VERSION 3.22)
project(talq VERSION 1.15.2 LANGUAGES CXX)

# The compiler cache, where there is one: every build folder gets it, not only the release
# script's. The test programs share most of their files with the app, and a file that was
# compiled once comes back in a fraction of a second.
if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(TALQ_CCACHE ccache)
    if(TALQ_CCACHE)
        set(CMAKE_C_COMPILER_LAUNCHER "${TALQ_CCACHE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${TALQ_CCACHE}")
    endif()
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 REQUIRED COMPONENTS
    Concurrent
    Core
    Gui
    Multimedia
    Network
    OpenGL
    Sql
    Svg
    WebSockets
    Widgets
    GuiPrivate
)

# Markdown (src/core/MarkdownHtml.cpp): messages are parsed as CommonMark + GFM,
# the grammar Talk's own client draws, by md4c -- the same parser Qt uses for
# QTextDocument::setMarkdown, and a package qt6-base already depends on in the
# build MSYS2. Linked STATICALLY when the archive is there: a missing DLL is a
# dead app (see the updater notes), and this is a few hundred KB of C.
# Every target that compiles src/models/Message.cpp links talq-markdown; the
# loop that does it is at the end of this file, once they all exist.
find_path(TALQ_MD4C_INCLUDE_DIR md4c.h REQUIRED)
find_library(TALQ_MD4C_LIBRARY NAMES libmd4c.a md4c REQUIRED)
add_library(talq-markdown STATIC src/core/MarkdownHtml.cpp)
target_include_directories(talq-markdown PUBLIC src ${TALQ_MD4C_INCLUDE_DIR})
target_link_libraries(talq-markdown PUBLIC Qt6::Core ${TALQ_MD4C_LIBRARY})

# QR code for "TalQ for your phone" (src/core/PhoneAppCode.h): Nayuki's QR Code
# generator library, C++ version, vendored UNMODIFIED in third_party/qrcodegen
# (MIT, listed in THIRD-PARTY-NOTICES.md). One .cpp of pure computation, linked
# statically; nothing outside PhoneAppCode.cpp includes it.
add_library(talq-qrcodegen STATIC third_party/qrcodegen/qrcodegen.cpp)
target_include_directories(talq-qrcodegen PUBLIC third_party/qrcodegen)

# Mark-of-the-Web for files saved from a chat (src/core/DownloadMark.h): Windows' Attachment
# Services over COM, hence ole32. MessageListModel.cpp calls it, so every target that compiles
# that file links this; the loop that does it for the test targets is at the end of this file.
add_library(talq-download-mark STATIC src/core/DownloadMark.cpp)
target_include_directories(talq-download-mark PUBLIC src)
target_link_libraries(talq-download-mark PUBLIC Qt6::Core)
if(WIN32)
    target_link_libraries(talq-download-mark PRIVATE ole32)
endif()

# GStreamer (for calls)
set(GSTREAMER_ROOT "C:/msys64/mingw64" CACHE PATH "GStreamer installation root")
set(GST_INCLUDE_DIRS
    "${GSTREAMER_ROOT}/include/gstreamer-1.0"
    "${GSTREAMER_ROOT}/include/glib-2.0"
    "${GSTREAMER_ROOT}/lib/glib-2.0/include"
    "${GSTREAMER_ROOT}/include"
)
set(GST_LIBRARY_DIRS "${GSTREAMER_ROOT}/lib")
set(GST_LIBRARIES gstreamer-1.0 gstsdp-1.0 gstwebrtc-1.0 gstapp-1.0 gstbase-1.0 gstvideo-1.0 gstrtp-1.0 gobject-2.0 glib-2.0 intl)

find_package(Python3 COMPONENTS Interpreter)

add_custom_command(
    OUTPUT  ${CMAKE_SOURCE_DIR}/src/core/EmojiData_generated.cpp
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/gen-emoji-data.py
            ${CMAKE_SOURCE_DIR}/resources/emoji-data-source.json
            ${CMAKE_SOURCE_DIR}/src/core/EmojiData_generated.cpp
    DEPENDS ${CMAKE_SOURCE_DIR}/resources/emoji-data-source.json
            ${CMAKE_SOURCE_DIR}/scripts/gen-emoji-data.py
    COMMENT "Regenerating EmojiData_generated.cpp"
)

qt_add_executable(talq
    src/main.cpp
    src/core/ApiClient.cpp
    src/core/AuthManager.cpp
    src/core/BackgroundAccounts.cpp
    src/core/MessageCache.cpp
    src/core/MessagePoller.cpp
    src/core/NotificationManager.cpp
    src/core/PushClient.cpp
    src/core/EntryController.cpp
    src/core/SignalingClient.cpp
    src/core/Version.cpp
    src/core/CtiClient.cpp
    src/core/WebSocketProxy.cpp
    src/core/SystemProxy.cpp
    src/core/MediaProxy.cpp
    src/core/IceStats.cpp
    src/core/CtiService.cpp
    src/core/ShiftStatusService.cpp
    src/core/LinkPreviewService.cpp
    src/core/ReactionWhoService.cpp
    src/core/VoiceTranscriptService.cpp
    src/core/FolderStore.cpp
    src/core/FolderSyncController.cpp
    src/core/FolderSyncMeta.cpp
    src/core/SettingsSyncController.cpp
    src/core/SettingsSyncNative.cpp
    src/models/Conversation.cpp
    src/models/Message.cpp
    src/models/ConversationListModel.cpp
    src/models/MessageListModel.cpp
    src/core/StickerStore.h
    src/core/StickerStore.cpp
    src/models/ThreadListModel.cpp
    src/models/TopicSeenSync.cpp
    src/core/PublishPipeline.cpp
    src/core/CameraExposurePriority.cpp
    src/core/AudioDeviceLog.cpp
    src/core/SubscribePipeline.cpp
    src/core/SubscribeWebrtcSrc.cpp
    src/core/Diagnostics.cpp
    src/core/WasapiDucking.cpp
    src/core/MicInUse.cpp
    src/core/VideoFrameProvider.h
    src/core/VideoFrameProvider.cpp
    src/core/MediaDeviceManager.cpp
    src/core/MicTester.h
    src/core/MicTester.cpp
    src/core/CalendarBusy.h
    src/core/UserStatusManager.h
    src/core/UserStatusManager.cpp
    src/core/CallManager.cpp
    src/core/CallParticipant.cpp
    src/core/CallKind.h
    src/core/CallHistoryLogic.h
    src/core/CallLog.h
    src/core/CallLog.cpp
    src/core/CallHistory.h
    src/core/CallHistory.cpp
    src/core/ScreenSharePipeline.cpp
    src/core/HwEncoderProbe.h
    src/core/HwEncoderProbe.cpp
    src/core/PowerStateInhibitor.h
    src/core/PowerStateInhibitor.cpp
    src/core/CallSignaling.cpp
    src/core/DebugMonitor.cpp
    src/core/AppSettings.cpp
    src/core/UpdateChecker.h
    src/core/UpdateChecker.cpp
    src/core/Organisation.cpp
    src/core/DebugLogSender.h
    src/core/DebugLogSender.cpp
    src/core/Takeover.cpp
    src/core/AudioPlayer.h
    src/core/AudioPlayer.cpp
    src/core/MediaStreamSource.h
    src/core/MediaStreamSource.cpp
    src/core/VideoPlayer.h
    src/core/VideoPlayer.cpp
    src/core/PollCardService.h
    src/core/PollCardService.cpp
    src/core/VoiceWaveform.h
    src/core/VoiceWaveform.cpp
    src/core/PlayedVoiceStore.h
    src/core/VoiceRecorder.h
    src/core/VoiceRecorder.cpp
    src/painter/PainterTheme.cpp
    src/painter/LayoutEngine.cpp
    src/painter/ChatPainter.cpp
    src/painter/ChatPattern.cpp
    src/painter/ChatPattern.h
    src/painter/SidebarPainter.cpp
    src/painter/HeaderPainter.cpp
    src/painter/ThreadsPainter.h
    src/painter/ThreadsPainter.cpp
    src/painter/EmojiTextRenderer.h
    src/painter/EmojiTextRenderer.cpp
    src/painter/VectorIcons.h
    src/ui/MainWindow.cpp
    src/ui/ComposerWidget.cpp
    src/ui/LoginWidget.cpp
    src/ui/AddAccountDialog.cpp
    src/ui/OrganisationDialog.cpp
    src/ui/SplashArt.cpp
    src/ui/HomeScene.cpp
    src/ui/HomeScene.h
    src/ui/CodenameAboutDialog.cpp
    src/ui/SettingsDialog.cpp
    src/ui/SettingsParts.h
    src/ui/CloseBehavior.h
    src/ui/BgPreviewSource.cpp
    src/ui/BgPreviewSource.h
    src/ui/CallStage.cpp
    src/ui/CallWindow.cpp
    src/ui/CallPipWidget.h
    src/ui/CallPipWidget.cpp
    src/ui/StatusPopover.h
    src/ui/StatusPopover.cpp
    src/ui/AppStyle.h
    src/ui/AppStyle.cpp
    src/ui/SearchFieldClear.h
    src/ui/SearchFieldClear.cpp
    src/ui/TalqIconButton.h
    src/ui/TalqIconButton.cpp
    src/ui/SharePickerDialog.cpp
    src/ui/SelectionBarWidget.h
    src/ui/SelectionBarWidget.cpp
    src/ui/ConversationPickerDialog.h
    src/ui/ConversationPickerDialog.cpp
    src/ui/PollDialog.cpp
    src/ui/PollAnswerRow.h
    src/ui/BreakoutRoomsDialog.cpp
    src/ui/ChatSummaryDialog.cpp
    src/ui/SubscribedTopicsDialog.cpp
    src/ui/ScheduledMessagesDialog.h
    src/ui/ScheduledMessagesDialog.cpp
    src/ui/NotificationPopup.h
    src/ui/NotificationPopup.cpp
    src/ui/IncomingCallCard.h
    src/ui/IncomingCallCard.cpp
    src/ui/CallerCardPopup.cpp
    src/ui/InfoCardBody.h
    src/ui/InfoCardBody.cpp
    src/ui/PersonCardPopup.h
    src/ui/PersonCardPopup.cpp
    src/ui/NotificationStack.h
    src/ui/NotificationStack.cpp
    src/ui/EmojiPickerWidget.h
    src/ui/EmojiPickerWidget.cpp
    src/ui/StickerPicker.h
    src/ui/StickerPicker.cpp
    src/ui/StickerButton.h
    src/ui/StickerPreview.h
    src/ui/StickerBrowser.h
    src/ui/StickerBrowser.cpp
    src/ui/ImageViewerDialog.h
    src/ui/ImageViewerDialog.cpp
    src/ui/VideoSurface.h
    src/ui/VideoSurface.cpp
    src/ui/ImageClipboard.h
    src/ui/ImageClipboard.cpp
    src/core/EmojiData.h
    src/core/EmojiData.cpp
    src/core/EmojiData_generated.cpp
    src/core/MentionCandidate.h
    src/core/BotInfo.h
    src/core/NcFileEntry.h
    src/core/NcUser.h
    src/core/Reminder.h
    src/core/RoomParticipant.h
    src/core/SearchHit.h
    src/ui/ConversationInfoDialog.h
    src/ui/ConversationInfoDialog.cpp
    src/ui/ScreenFit.h
    src/ui/WindowOnScreen.h
    src/ui/NewChatDialog.h
    src/ui/NewChatDialog.cpp
    src/ui/NextcloudFilePickerDialog.h
    src/ui/NextcloudFilePickerDialog.cpp
    src/ui/TopicTabBar.h
    src/ui/TopicTabBar.cpp
    src/ui/TopicListPanel.h
    src/ui/TopicListPanel.cpp
    src/ui/CallsList.h
    src/ui/CallsList.cpp
    src/ui/TopicMenu.h
    src/ui/ElidedLabel.h
    src/ui/ListFade.h
    src/ui/AccountStrip.h
    src/ui/AccountTabs.h
    src/ui/AccountStrip.cpp
    src/ui/AccountTabs.cpp
    src/ui/FolderStrip.h
    src/ui/FolderStrip.cpp
    src/core/FolderIcons.h
    src/ui/TopicMarks.h
    src/core/TopicTitle.h
    src/core/TopicOrder.h
    src/core/TopicView.h
    src/ui/ShareOverlay.h
    src/ui/ShareOverlay.cpp
    src/ui/UpcomingRemindersDialog.h
    src/ui/UpcomingRemindersDialog.cpp
    src/core/PhoneAppCode.h
    src/core/PhoneAppCode.cpp
    src/ui/PhoneAppDialog.h
    src/ui/PhoneAppDialog.cpp
    src/ui/ContentRules.h
    src/ui/ContentRules.cpp
    src/ui/ReportMail.h
    src/core/MediaRegistry.h
    src/ui/ReportDialog.h
    src/ui/ReportDialog.cpp
    src/core/BackgroundEngine.cpp
    src/core/BackgroundEngine.h
    src/core/BackgroundWorker.cpp
    src/core/BackgroundWorker.h
    src/core/BackgroundCompositor.cpp
    src/core/BackgroundCompositor.h
    src/core/TfliteSegmenter.cpp
    src/core/TfliteSegmenter.h
    resources/resources.qrc
    resources/twemoji.qrc
    resources/changelog.qrc
    resources/sounds.qrc
    resources/backgrounds.qrc
    resources/patterns.qrc
    resources/stickers.qrc
    resources/splash.qrc
    resources/home.qrc
    ${CMAKE_CURRENT_BINARY_DIR}/talq.rc
)

# Windows version resource. Generated so FILEVERSION/ProductVersion track the
# release version above instead of being hand-typed: the literal had drifted to
# 0.8.3 while we shipped 0.60.3, and nothing in the build compared the two, so
# every Explorer Properties dialog and signed binary carried the wrong version.
#
# Do NOT write the project(...) declaration verbatim in a comment anywhere in this
# file: scripts/build-release.sh greps for that exact text to read the version, and
# a second match silently corrupts it (it did — this comment used to do it).
configure_file(resources/talq.rc.in ${CMAKE_CURRENT_BINARY_DIR}/talq.rc @ONLY)

# Build timestamp
string(TIMESTAMP TALQ_BUILD_TS "%m%d-%H%M")
# The version, the codename and the build time reach ONE small file, Version.cpp
# (talq::appVersion() and friends). As target-wide defines they changed every compile
# command and emptied the ccache; as defines of the six files that read them they
# still had the two largest files of the app compiled anew for every build, as the
# time differs each time. Never put them on another file.
#
# Codename RULE: per MINOR LINE, shared across ALL patch releases of that line —
# do NOT vary it per patch. 150th-anniv April-Uprising thread: 0.39.x "Aprilsko
# Vastanie" → 0.40.x "Panagyurishte" → 0.41.x "Koprivshtitsa". 0.42.x pivoted to
# Hitchhiker's-Guide "Deep Thought" (computed 42). 0.43.x BETA = "Magrathea",
# the Guide's legendary planet-building world. Locked 2026-05-29.
#
# 0.65.x is a DELIBERATE EXCEPTION to the "new minor line, new codename" half of
# that thread: it carries 0.64.x's name with a suffix — "Blue Fiesta Week 4
# Re-match" — because it is the return leg of the same fixture, away in Athens
# on 2026-08-25. This is intentional; do not "correct" it back to a fresh
# codename. The per-patch half of the rule still holds: every 0.65.x patch
# release keeps this exact string.
#
# 0.66.x IS DELIBERATELY SKIPPED. Odd minors are beta lines and even minors are
# stable, so 0.66.x would have been the stable cut of the 0.65.x work; it was
# passed over on purpose so the CTI screen-pop — a large enough addition to
# want its own line — lands in 0.67.x. There is no missing release to hunt for.
# The codename carries across unchanged, by the same exception as above.
#
# 0.69.x RETURNS TO THE BULGARIAN-HISTORY THREAD as "Saedinenie" — Съединение,
# the Unification of Bulgaria with Eastern Rumelia on 6 September 1885, and the
# official holiday falling inside this beta window. The Blue Fiesta run
# (0.58.x–0.68.x) was the football detour; this picks the original thread back
# up, and follows 0.39.x's EVENT-name pattern rather than the place-name pattern
# of 0.40.x/0.41.x. Chosen 2026-08-28.
#
# 0.70.x CONTINUES THE THREAD as "Slivnitsa" -- Сливница, 5-7 November 1885,
# the battle that defended the Unification two months after 0.69.x's
# "Saedinenie" declared it. It picks up exactly where that blurb ends, and the
# fixture fits the release: an even minor is the STABLE cut of the odd line
# before it, so 0.70.0 is the one that makes the 0.69.x work hold. Event-name
# pattern, as with Saedinenie and 0.39.x. Chosen 2026-09-01.
#
# 0.71.x IS "First School Day" -- Първи учебен ден, 15 September.
#
# The date is not the obvious one. Bulgarian schools went back on 1 SEPTEMBER
# until 1921, when Aleksandar Stamboliyski's agrarian government moved it to the
# 15th on the proposal of his education minister, Stoyan Omarchevski. The reason
# was practical rather than ceremonial: it left children two more weeks in the
# autumn to help their parents bring in the harvest, in an economy that was
# overwhelmingly agrarian.
#
# The harvest reason is long gone and the date stayed anyway -- which is the
# part that suits this line. 0.71.x is largely about things that were decided
# for one set of conditions and quietly outlived them: an ICE-TCP flag set for
# a cross-region bug that turned out to gate nothing we needed, a nearest-server
# probe written before anyone here had met a corporate proxy, and a notification
# design withdrawn in 0.51.7 whose reasoning still held even as the problem it
# was withdrawn for changed shape.
#
# It also keeps the Bulgarian thread running (0.39.x Aprilsko Vastanie -> 0.40.x
# Panagyurishte -> 0.41.x Koprivshtitsa -> 0.69.x Saedinenie -> 0.70.x
# Slivnitsa), and follows the EVENT-name pattern rather than the place-name one.
# Chosen by Kalin, 2026-09-10.
# Sources: tribune.bg, tvn.bg, banker.bg (15 Sept 1921, Omarchevski/Stamboliyski).
#
# 0.72.x KEEPS "First School Day" -- a deliberate exception to the one-name-per
# -minor-line rule, made at Kalin's request. 0.72.0 is the STABLE cut of exactly
# the 0.71.x work and nothing else, so the shared name says that plainly; a new
# codename here would imply a new body of work and hide the promotion. This is
# the same kind of exception as the 0.66.x skip above, and like that one it is
# recorded rather than silently done. Decided 2026-09-11.
#
# 0.73.x IS "Nezavisimost" -- Независимост, the Declaration of Independence of
# 22 September 1908. The date is the OLD STYLE one: Bulgaria kept the Julian
# calendar until 1916, so the same day fell on 5 October in the Gregorian
# calendar, and the holiday still keeps the 22nd. Prince Ferdinand read the
# manifesto in the church of the Holy Forty Martyrs at Veliko Tarnovo and took
# the title of Tsar; the Ottoman Empire recognised it in April 1909.
#
# It continues the Bulgarian-history thread (0.69.x Saedinenie, 6 Sept 1885 ->
# 0.70.x Slivnitsa, Nov 1885 -> 0.71.x/0.72.x First School Day, 15 Sept ->
# 0.73.x Nezavisimost, 22 Sept 1908) and follows the EVENT-name pattern. It is
# the name that was proposed for 0.72.x on 2026-09-11 and set aside when Kalin
# chose to carry "First School Day" across the stable cut; it comes back for
# the next line, which is a new BETA. 0.73.x is odd, so it is the beta line.
# Chosen by Kalin, 2026-09-21, the day before the holiday.
# Sources: bta.bg (22 Sept 1908; 14 Apr 1916 calendar switch), bas.bg,
# historymuseum.org (22-09-day), and Scelle, "Bulgarian Independence", AJIL 1912
# (prints the 1909 protocol texts).
#
# 0.74.x IS "Ravnodenstvie" -- Равноденствие, the equinox, literally "equal day".
# The September equinox of 2026 fell at 00:05 UTC on 23 September: 03:05 in
# Sofia, 02:05 in Johannesburg. The same instant is the astronomical start of
# autumn in Bulgaria and of spring in South Africa -- one moment, two seasons.
#
# It steps off the Bulgarian-history thread for one line (a season, not an
# event) while keeping the transliterated-Bulgarian form of Saedinenie and
# Nezavisimost. 0.74.x is even, so it is STABLE: the 0.73.x beta work plus
# "Copy image". Chosen by Kalin, 2026-09-26. "Buditeli" (1 November) was
# offered and held back for a line cut nearer that date.
# Sources: timeanddate.com and earthsky.org (2026 September equinox, 00:05 UTC).
#
# 0.75.x IS "Buditeli" -- Будители, the National Revival Leaders, honoured on
# 1 November (Ден на народните будители). The day was first marked in Plovdiv
# in 1909; in 1922 Stoyan Omarchevski, education minister in Aleksandar
# Stamboliyski's government -- the same pair who moved the school year to 15
# September, see 0.71.x -- proposed it as a national day, and a royal decree of
# 1923 made it an official holiday. It was abolished in 1945 and restored in
# 1992. It returns to the Bulgarian-history thread (0.69.x Saedinenie -> 0.70.x
# Slivnitsa -> 0.71.x/0.72.x First School Day -> 0.73.x Nezavisimost) after
# 0.74.x's step into the calendar, and follows the EVENT-name pattern. 0.75.x is
# odd, so it is the BETA line: the copy button on code blocks and the code
# paste work. Offered and held back at 0.74.x for a line cut nearer 1 November
# (homework #1); chosen by Kalin, 2026-10-14. The homework note's reason for the
# date (St Ivan Rilski's 19 October Old Style = 1 November) was NOT confirmed by
# the sources checked and is deliberately not stated in the blurb.
# Sources: bta.bg, bnt.bg, old-news.bnr.bg, novinite.com (1909 Plovdiv, 1922
# Omarchevski, the 1923 decree, 1945 and 1992).
#
# 0.76.x KEEPS "Buditeli": 0.76.x is even, so it is the STABLE line, and it
# promotes the 0.75.x beta -- the name carries across the cut exactly as
# "First School Day" did from 0.71.x to 0.72.x, instead of a fresh name.
# Decided by Kalin, 2026-10-15, when he asked for a new stable.
#
# 0.77.x IS "Vsi Svetii" -- Вси светии, All Saints: the day the Church remembers
# every saint, the famous and the unknown. The Western church keeps it on
# 1 November, and its eve, 31 October, is All Hallows' Eve, which is where
# "Halloween" comes from. Kalin picked 31 October / Halloween (2026-10-21) and
# named the Bulgarian form himself, so the codename is that form in the
# transliterated style of Saedinenie, Nezavisimost and Buditeli, with the
# Cyrillic in the blurb. 0.77.x is odd, so it is the BETA line: link previews
# under messages and the receive audio buffer that was meant to be 400 ms and
# never was. The blurb does not state a Bulgarian date for the feast; the
# Orthodox All Saints Sunday (first Sunday after Pentecost) is mentioned only
# as the Orthodox church's own day.
#
# 0.78.x KEEPS "Vsi Svetii": 0.78.x is even, so it is the STABLE line, and it
# promotes the 0.77.x beta -- the name carries across the cut exactly as
# "Buditeli" did from 0.75.x to 0.76.x and "First School Day" from 0.71.x to
# 0.72.x, instead of a fresh name. Carried over on that precedent when Kalin
# asked for a new stable, 2026-10-26.
#
# 0.79.x IS "Arhangelovden" -- Архангелов ден, 8 November: the Church's feast of the
# Archangel Michael and the other bodiless heavenly powers (Събор на св. архангел
# Михаил и другите небесни безплътни сили), described by the Bulgarian National Radio
# as the second biggest autumn feast in Bulgarian folk tradition, after Dimitrovden
# (St Dimitar), and the name day of everyone called Angel, Angelina, Archangel,
# Gavril and a few more. It follows Vsi Svetii (1 November) in the calendar thread
# rather than the history one (Saedinenie -> Slivnitsa -> Nezavisimost). Offered by
# the model on 2026-10-29 with Andreevden (30 November) and Nikulden (6 December);
# chosen by Kalin the same day, 0.79.x being a NEW minor line and so needing a new
# name. 0.79.x is odd, so it is the BETA line: the echo canceller notices when the
# signal it cancels against has gone silent (a headset plugged in mid-call did that
# on 2026-10-29) and re-opens it, and the log gains the readings needed to tell a
# dead reference, and a quiet talker, from a healthy call.
# Sources (BNR English, now served from old-news.bnr.bg):
# old-news.bnr.bg/en/post/100757850 (day-of-archangel-michael-the-warrior-angel) and
# old-news.bnr.bg/en/post/100893827 (nov-8-orthodox-christians-honor-st-archangel-michael).
#
# 0.80.x KEEPS "Arhangelovden": 0.80.x is even, so it is the STABLE line, and it
# promotes the 0.79.x beta -- the name carries across the cut, as before.
#
# 0.81.x IS "Friday 13th" -- 13 November 2026 is a Friday, so a Friday the 13th. It
# keeps to the calendar thread (Vsi Svetii, Arhangelovden), in English like "First
# School Day". Offered by Kalin on 2026-11-11 ("As November Friday is 13th"); 0.81.x
# being a NEW minor line it needs a new name. It is odd, so it is the BETA line: a chat or a
# topic set to Never / Mentions only stops popping up (the setting was saved and
# shown but never read), and a muted chat's unread count becomes optional.
#
# 0.82.x IS "Andreevden" -- Андреевден, St Andrew's Day, 30 November. The stable line
# usually keeps its beta's name (0.80.x kept "Arhangelovden"); Kalin chose a new one for
# this cut on 2026-11-23, still on the calendar thread. In folk tradition it is also
# Mechkinden, Bear Day (the saint harnessed a bear to his plough after it ate his ox), and
# from it the day is said to grow by one millet grain a day. It is even, so it is the
# STABLE line: it promotes the 0.81.x beta and adds the phone code, folders A to Z and a
# long list of small repairs. Sources (BNR English): bnr.bg/en/post/100902884
# (st-andrews-day-legends-beliefs-customs) and bnr.bg/en/post/101565179.
#
# 0.83.x was built as the "Nikulden" beta on 2026-11-29 and never published: its one fix
# (people who join a call with sound only are heard) went straight to the stable line
# instead, so the name is free again.
#
# 0.84.x IS "1984" -- George Orwell's Nineteen Eighty-Four: the 1949 novel, and the film
# made in the year itself, written and directed by Michael Radford, with John Hurt as
# Winston Smith and Richard Burton, in his last screen role, as O'Brien. Kalin's pick,
# 2026-11-29 ("based on the movie and story"); it leaves the calendar thread. It is even,
# so it is the STABLE line: it promotes 0.82.0 with the sound-only fix, and its last
# per-organisation build wrote the handoff record the one app takes an install over from
# (format: src/core/OrgHandoff.h). Source: en.wikipedia.org/wiki/Nineteen_Eighty-Four_(1984_film).
#
# 1.0.x IS "ONE" -- Metallica's "One" (...And Justice for All, 1988): their first music video
# and, in 1990, their first Grammy. The first official version: one app for everyone, an
# organisation applied from its invite code. Kalin's pick, 2026-11-29. Even minor: stable.
#
# 1.1.x IS "Student Day" -- 8 December, the Day of Bulgarian university students. It began in
# 1903 (some sources say 1902) at Sofia University as the feast of its patron St Kliment Ohridski (25 November old
# style, 8 December since the calendar change of 1916), and since 1994 the Council of Rectors
# makes it a holiday from classes for every university student in the country. Kalin's pick,
# 2026-12-07; the line was released on the day itself. Odd minor: beta. Sources:
# novinite.com/articles/212611 and uni-sofia.bg (university holidays).
#
# 1.2.x IS "St Anna" -- 9 December, the day the Orthodox Church keeps the Conception of the Mother
# of God by St Anna. Bulgarian folk tradition calls it Aninden (Анинден) or Anyovden; St Anna is
# held to be a patron of marriage, motherhood and the family, and it is the name day of everyone
# called Ana, Anna, Ani, Anka, Yanko or Yanka. Kalin's pick, 2026-12-09; the line was released on
# the day itself. Even minor: stable. It promotes the 1.1.x "Student Day" beta under a new name, as
# 0.82.x "Andreevden" did. Sources (BNR English, old-news.bnr.bg/en/post/): 101201876
# (bulgarian-orthodox-church-honors-conception-of-most-holy-theotokos-by-saint-anna) and 101748118
# (christians-in-bulgaria-mark-day-of-st-anne-patron-of-motherhood).
#
# 1.3.x IS "Human Rights Day" -- 10 December, the day in 1948 when the United Nations General
# Assembly, meeting in Paris, adopted the Universal Declaration of Human Rights; since 1950 the
# United Nations keeps the date as Human Rights Day. Picked for the day the line was released,
# 2026-12-10, while Kalin had left the release to run on its own; his to rename. Odd minor: beta.
# Source: un.org/en/observances/human-rights-day.
#
# 1.4.x IS "UNICEF Day" -- 11 December, the day in 1946 when the United Nations General Assembly
# created UNICEF, the United Nations Children's Fund. Kalin's pick, 2026-12-11, the day the line
# was released. Even minor: stable. It promotes the 1.3.x "Human Rights Day" beta under a new
# name, as 1.2.x "St Anna" did. Each line has its own splash picture (resources/splash/, Kalin's
# idea the same day). Source: unicef.org/about-unicef (founded 11 December 1946).
#
# 1.5.x IS "Ignazhden" -- 20 December, St Ignatius' day, when the Christmas season begins in
# Bulgarian tradition (the first visitor of the day, the polazhenik, brings the house its luck
# for the year). Kalin's pick, 2026-12-12. Odd minor: beta. The beta and the stable that later
# promotes it each get their own splash picture (Kalin, 2026-12-12).
#
# 1.6.x IS "S Levski Do Kraia" -- "with Levski to the end", for PFC Levski Sofia. Kalin's pick,
# 2026-12-15, the evening Levski put Ludogorets out of the Bulgarian Cup, 2:1 after extra time,
# with the winner in the 112th minute. Even minor: stable. It promotes the 1.5.x "Ignazhden"
# beta. Source: focus-news.net/sport/3072729.html.
#
# 1.7.x IS "Koleda" -- Bulgarian Christmas, 25 December; in the night before it the koledari go
# from house to house and sing for health and a good year. Kalin's pick, 2026-12-17. Odd minor:
# beta.
#
# 1.8.x KEEPS "Koleda": the stable line that promotes the 1.7.x beta, released a week before
# the day itself. Kalin's word, 2026-12-18: "We keep Koleda".
#
# 1.9.x KEEPS "Koleda" too: every release up to 26 December 2026 does, whatever its number.
# Kalin's word, 2026-12-19. The first release after that day needs a new name. Odd minor: beta.
#
# 1.10.x KEEPS "Koleda": the stable line that promotes the 1.9.x beta, 2026-12-20. The build that
# goes to the Microsoft Store.
#
# 1.11.x KEEPS "Koleda" (before 26 December). Odd minor: beta. So do 1.12, 1.13 and 1.14, the last line of 2026.
#
# 1.15.x IS "Surva" -- the Bulgarian New Year greeting, 1 January: children go from house to house and tap people
# on the back with a decorated cornel branch (survachka), wishing them health. Kalin's pick, 2026-12-30, for the
# first beta of 2027. Odd minor: beta.
set_source_files_properties(src/core/Version.cpp PROPERTIES COMPILE_DEFINITIONS
      "TALQ_VERSION=\"${PROJECT_VERSION}\";TALQ_VERSION_NAME=\"Surva\";TALQ_BUILD_TS=\"${TALQ_BUILD_TS}\""
)

# Pre-release flag: when build-release.sh is invoked with --beta it
# passes -DTALQ_PRERELEASE=ON; that bakes the compile define into the
# binary so the UI can show a "PRE-RELEASE" badge regardless of which
# channel ultimately served the user. Stable builds are unaffected.
option(TALQ_PRERELEASE "Mark this binary as a pre-release/beta build" OFF)
if(TALQ_PRERELEASE)
    target_compile_definitions(talq PRIVATE TALQ_PRERELEASE)
    message(STATUS "TalQ: PRE-RELEASE build (UI will show a beta badge)")
endif()

# Headless CallManager self-test (`talq.exe --selftest-call`, src/core/CallSelfTest.*;
# how to run it: the development repository's test guide). It is a TEST SEAM: it remaps HKEY_CURRENT_USER
# for its process, spawns a second process and logs in as the test bots, none of which
# belongs in a shipped client. So it is ON only for Debug (daily development)
# configurations and OFF for everything else, and the release build passes
# -DTALQ_SELFTEST=OFF explicitly (an explicit -D beats a stale cache value; the incident
# that taught that is written up in the release build script, not public) and refuses
# to package a talq.exe that carries it.
# A build without it answers `--selftest-call` with exit code 64 instead of starting TalQ.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(_talq_selftest_default ON)
else()
    set(_talq_selftest_default OFF)
endif()
# Organisation mode: brand files are AES-256-GCM + Ed25519 (src/core/org), via libcrypto,
# which the app already ships for GStreamer.
file(GLOB TALQ_ORG_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/core/org/*.cpp")
target_sources(talq PRIVATE ${TALQ_ORG_SOURCES})
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
target_link_libraries(talq PRIVATE OpenSSL::Crypto)

# Side-by-side test build: runs next to an installed TalQ without touching it
# (src/core/InstanceProfile.h). Never set for a release.
option(TALQ_SIDE_BY_SIDE "Build a side-by-side test version (never ship)" OFF)
if(TALQ_SIDE_BY_SIDE)
    target_compile_definitions(talq PRIVATE TALQ_SIDE_BY_SIDE)
    message(STATUS "TalQ: SIDE-BY-SIDE test build")
endif()

option(TALQ_SELFTEST "Build the hidden --selftest-call mode (test seam, never ship)"
       ${_talq_selftest_default})
if(TALQ_SELFTEST)
    target_sources(talq PRIVATE src/core/CallSelfTest.h src/core/CallSelfTest.cpp)
    target_compile_definitions(talq PRIVATE TALQ_SELFTEST)
    message(STATUS "TalQ: --selftest-call ENABLED (test seam; release builds must not have it)")
endif()

# #20 Video background blur + replace. Build-time gate so the feature can be
# stripped out of slim ports until the TFLite + GL composite stack is fully
# wired. Default ON; runtime behaviour is ALSO gated by the
# Talk/Backgrounds/virtualBackgroundEnabled QSetting (default false), so
# turning this on at build time alone doesn't change any user-visible
# state — the engine is a pass-through until the user opts in.
option(TALQ_BG "Build the video-background blur + replace stack" ON)
if(TALQ_BG)
    target_compile_definitions(talq PRIVATE TALQ_BG)
    message(STATUS "TalQ: video-background stack ENABLED (#20)")
endif()

# #20 Phase 2e — ONNX Runtime for real selfie segmentation. Vendored
# under third_party/onnxruntime/ (Windows x64 prebuilt from
# microsoft/onnxruntime v1.20.1, MIT-licensed redistribution). The
# import library is mingw-generated via gendef + dlltool from the .dll.
# Default ON when TALQ_BG is on; the option exists so a slim port
# (e.g. a CI build that doesn't need the engine) can drop it.
option(TALQ_BG_ORT "Link ONNX Runtime for real selfie segmentation" ON)
if(TALQ_BG AND TALQ_BG_ORT)
    set(_ort_dir "${CMAKE_SOURCE_DIR}/third_party/onnxruntime")
    if(NOT EXISTS "${_ort_dir}/lib/libonnxruntime.dll.a")
        message(FATAL_ERROR
            "TALQ_BG_ORT=ON but ${_ort_dir}/lib/libonnxruntime.dll.a is "
            "missing. Re-run gendef/dlltool, or disable with "
            "-DTALQ_BG_ORT=OFF for a stub-only build.")
    endif()
    target_include_directories(talq PRIVATE "${_ort_dir}/include")
    target_link_directories(talq PRIVATE   "${_ort_dir}/lib")
    target_link_libraries(talq PRIVATE     onnxruntime)
    target_compile_definitions(talq PRIVATE TALQ_BG_ORT)
    message(STATUS "TalQ: ONNX Runtime ENABLED for selfie segmentation (#20 Phase 2e)")
endif()


target_include_directories(talq PRIVATE src ${GST_INCLUDE_DIRS})
target_link_directories(talq PRIVATE ${GST_LIBRARY_DIRS})

target_link_libraries(talq PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::GuiPrivate
    Qt6::Network
    Qt6::OpenGL
    Qt6::Sql
    Qt6::WebSockets
    Qt6::Widgets
    Qt6::Svg
    Qt6::Concurrent
    Qt6::Multimedia
    ${GST_LIBRARIES}
    talq-markdown
    talq-qrcodegen
    talq-download-mark
)

# Windows-specific settings
if(WIN32)
    # Debug builds: show console for logging. Release: GUI only (no console).
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        set_target_properties(talq PROPERTIES WIN32_EXECUTABLE TRUE)
    endif()
    # dxgi: #74 hardware-encoder probe GPU signature (adapter LUID + driver ver).
    target_link_libraries(talq PRIVATE dwmapi winmm ole32 uuid dbghelp dxgi wtsapi32)
    # "Keep full frame rate in dim light" (src/core/CameraExposurePriority.cpp):
    # static GUID libraries only, mfuuid (MF_DEVSOURCE_*) and strmiids
    # (IID_IKsControl). mf.dll / mfplat.dll are loaded at run time on purpose
    # (not linked): an import would stop talq.exe starting on Windows N editions.
    target_link_libraries(talq PRIVATE mfuuid strmiids)
endif()

install(TARGETS talq RUNTIME DESTINATION bin)

# ==== sync-public truncates here (the generic app target is complete above; the private test harnesses below reference tests/ files that are not in the public mirror) ====
