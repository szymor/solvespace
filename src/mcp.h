//-----------------------------------------------------------------------------
// Control of the running program by an AI client, over a local socket. The
// other end is the MCP server in python/solvespace_mcp.py.
//-----------------------------------------------------------------------------

#ifndef SOLVESPACE_MCP_H
#define SOLVESPACE_MCP_H

#include <functional>
#include <memory>
#include <string>

#include "config.h"
#include "platform/gui.h"

namespace SolveSpace {
namespace Mcp {

// Start or stop listening, to agree with SS.allowMcp.
void Update();
// The program is about to exit normally.
void Exiting();
// Whether a request is being handled; then don't do anything that the user
// would have to finish, or that would take effect only later.
#if defined(HAVE_MCP)
bool HandlingRequest();
#else
inline bool HandlingRequest() { return false; }
#endif
// What to show in the configuration screen.
std::string StatusString();

// While a request is being handled, nobody is there to answer a dialog box.
// These return a stand-in that answers from the request, or NULL at any other
// time; the platform code calls them before it makes a real dialog box.
Platform::MessageDialogRef InterceptMessageDialog();
Platform::FileDialogRef InterceptFileDialog(bool isSave);
// A dialog box that the user has open; requests are refused until it closes.
void NoteUserDialog(const std::shared_ptr<void> &dialog);

// Implemented by the platform code: call this from the event loop whenever the
// file can be read, or written, until the result is released.
std::shared_ptr<void> WatchFile(int fd, bool forWriting, std::function<void()> onReady);

}
}

#endif
