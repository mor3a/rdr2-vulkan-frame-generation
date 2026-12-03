#pragma once
#include <string>
#include <vector>
namespace fgvk {
inline constexpr const char* kModVersion="2.3NR";
// Detailed diagnostics are controlled by the INI DebugLogging option.
inline bool IsBetaBuild(){ const char* v=kModVersion; for(const char* p=v; *p; ++p){ if(p[0]=='b'&&p[1]=='e'&&p[2]=='t'&&p[3]=='a') return true; } return false; }
enum class UpdateState { NotStarted, NotConfigured, Checking, Current, Available, Unavailable };
void StartUpdateCheck(bool menuOpened=false);
UpdateState GetUpdateState();
const char* LatestUpdateVersion();
const char* UpdateDownloadURL();
void OpenUpdateDownload(bool developerPreview=false);
void OpenSupportPage();   // the author's Patreon page
void OpenDiscordInvite();
bool UpdateBrowserOpening();
bool UpdateBrowserFailed();
// Changelog of the newest Nexus release, read from its file entry (GraphQL modFiles.changelogText).
enum class ChangelogState { Waiting, Ready, Empty, Unavailable };
struct ChangelogSnapshot { ChangelogState state=ChangelogState::Waiting; char version[32]{}; std::vector<std::string> lines;
  char prevVersion[32]{}; std::vector<std::string> prevLines; };   // the release before it (empty if none)
ChangelogSnapshot GetChangelog();
}
