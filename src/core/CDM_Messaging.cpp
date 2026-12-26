// Pilot-messaging helpers: raw Windows SendInput keystroke injection (static helpers) and the
// ATFCM/CDM private-message senders + isEvSlot. This is the final block of CDMSingle.cpp.
// Moved verbatim out of CDMSingle.cpp. See src/core/CDMGlobals.hpp for the shared-state rationale.

#include <commctrl.h>

#include <algorithm>
#include <exception>
#include <string_view>
#include <thread>

#include "CDMSingle.hpp"
#include "src/core/CDMGlobals.hpp"

static void replaceMessageToken(std::string& message, const std::string& token, const std::string& value) {
    size_t position = 0;
    while ((position = message.find(token, position)) != std::string::npos) {
        message.replace(position, token.length(), value);
        position += value.length();
    }
}

static void SendUnicodeChar(wchar_t ch) {
    INPUT in[2]{};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wScan = ch;
    in[0].ki.dwFlags = KEYEVENTF_UNICODE;

    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;

    SendInput(2, in, sizeof(INPUT));
}

static UINT SendEnter() {
    INPUT in[2]{};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = VK_RETURN;

    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;

    return SendInput(2, in, sizeof(INPUT));
}

// Types a string using Unicode input (reliable across layouts)
static bool TypeTextInstant(const std::string& text) {
    // Press + and Escape first
    INPUT plusDown{};
    plusDown.type = INPUT_KEYBOARD;
    plusDown.ki.wVk = VK_OEM_PLUS;

    INPUT plusUp = plusDown;
    plusUp.ki.dwFlags = KEYEVENTF_KEYUP;

    INPUT escDown{};
    escDown.type = INPUT_KEYBOARD;
    escDown.ki.wVk = VK_ESCAPE;

    INPUT escUp = escDown;
    escUp.ki.dwFlags = KEYEVENTF_KEYUP;

    // Convert to UTF-16
    int wlen = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return false;

    std::vector<wchar_t> wbuf((size_t)wlen);
    if (MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wbuf.data(), wlen) != wlen) {
        return false;
    }

    // Each character needs 2 INPUT events (down + up)
    std::vector<INPUT> inputs;
    inputs.reserve(4 + (wlen - 1) * 2);
    inputs.push_back(plusDown);
    inputs.push_back(plusUp);
    inputs.push_back(escDown);
    inputs.push_back(escUp);

    for (int i = 0; i < wlen - 1; ++i) {
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = wbuf[i];
        down.ki.dwFlags = KEYEVENTF_UNICODE;

        INPUT up = down;
        up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;

        inputs.push_back(down);
        inputs.push_back(up);
    }

    return SendInput((UINT)inputs.size(), inputs.data(), sizeof(INPUT)) == inputs.size();
}

static constexpr int CommandLineControlId = 1003;

static bool isCommandLineEdit(HWND edit) {
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(GetForegroundWindow(), &pid);

    wchar_t cls[32]{};

    return edit && GetFocus() == edit && pid == GetCurrentProcessId() && tid == GetCurrentThreadId() &&
           GetDlgCtrlID(edit) == CommandLineControlId && GetClassNameW(edit, cls, 32) != 0 &&
           _wcsicmp(cls, L"Edit") == 0;
}

static bool readCommandLineText(HWND edit, std::wstring& text) {
    wchar_t buffer[4096]{};

    SetLastError(0);
    int length = GetWindowTextW(edit, buffer, 4096);

    if ((length == 0 && GetLastError() != 0) || length >= 4095) {
        return false;
    }

    text.assign(buffer, length);
    return true;
}

static bool replaceCommandLineText(HWND edit, const std::wstring& text) { return SetWindowTextW(edit, text.c_str()); }

static bool restoreCommandLineText(HWND edit, const std::wstring& text, DWORD start, DWORD end) {
    if (!isCommandLineEdit(edit)) {
        return false;
    }

    if (!replaceCommandLineText(edit, text)) {
        return false;
    }

    SendMessageW(edit, EM_SETSEL, start, end);

    std::wstring current;
    return readCommandLineText(edit, current) && current == text;
}

static bool positionCanSendPm(const EuroScopePlugIn::CController& controller) {
    if (!controller.IsValid() || !controller.IsController()) {
        return false;
    }

    string position = controller.GetCallsign();
    if (position.size() <= 3) {
        return false;
    }

    constexpr std::string_view allowedPositions[] = {"_DEL", "_GND", "_RMP", "_DEP", "_TWR", "_APP", "_CTR", "_FMP"};

    return std::ranges::any_of(
        allowedPositions, [&position](std::string_view suffix) { return position.find(suffix) != std::string::npos; });
}

void CDM::OnTimer(int) { tryRestoreCommandLine(true); }

void CDM::sendAtfcmPrivateMessageToPilot(std::vector<std::string> flight) {
    if (!positionCanSendPm(ControllerMyself())) {
        sendMessage("You are not in a position able to send ATFCM messages to pilots.");
        return;
    }

    std::string message;

    const std::string& status = flight[10];

    if (status.find("FLS") != std::string::npos) {
        message = atfcm_fls_message;
        replaceMessageToken(message, "{CALLSIGN}", flight[0]);
        replaceMessageToken(message, "{EOBT}", flight[1]);
        replaceMessageToken(message, "{TOBT}", flight[2]);
    } else if (flight[6] != "") {
        message = atfcm_slot_message;
        replaceMessageToken(message, "{CALLSIGN}", flight[0]);
        replaceMessageToken(message, "{EOBT}", flight[1]);
        replaceMessageToken(message, "{TOBT}", flight[2]);
        replaceMessageToken(message, "{CTOT}", flight[6]);
        replaceMessageToken(message, "{REGUL}", flight[9]);
    } else {
        sendMessage("Unable to identify ATFCM status for flight " + flight[0] + ". Message not sent.");
        return;
    }

    message = ".msg " + flight[0] + " " + message;

    if (!sendPrivateMessage(message)) {
        return;
    }

    for (auto& row : relevantFlights) {
        if (row[0] == flight[0]) {
            row[11] = "true";
            break;
        }
    }

    runDetachedTask(&CDM::setCdmSts, flight[0], "ATFCMINFORMED/1");
}

void CDM::sendCdmPrivateMessageToPilot(string callsign) {
    if (!positionCanSendPm(ControllerMyself())) {
        sendMessage("You are not in a position able to send CDM messages to pilots.");
        return;
    }

    string msg = ".msg " + callsign + " " + pm_message;
    if (!sendPrivateMessage(msg)) {
        return;
    }

    bool found = false;
    for (const auto& flt : messagesSent) {
        if (flt == callsign) {
            found = true;
            break;
        }
    }
    if (!found) {
        messagesSent.push_back(callsign);
    }

    runDetachedTask(&CDM::setCdmSts, callsign, "INFORMED/1");
}

bool CDM::isEvSlot(string callsign) {
    for (size_t i = 0; i < evCtots.size(); i++) {
        if (evCtots[i][0] == callsign && evCtots[i][1] != "") {
            return true;
        }
    }
    return false;
}

void CDM::registerCommandLineCallback(HWND edit) {
    HWND parent = GetParent(edit);
    if (parent) {
        DWORD_PTR pThis = reinterpret_cast<DWORD_PTR>(this);

        cmdRestoreMessage_ = RegisterWindowMessageW(L"CDM.CommandLineRestore");
        if (cmdRestoreMessage_ && SetWindowSubclass(parent, commandLineCallback, subclassId_, pThis)) {
            cmdParent_ = parent;
        }
    }

    if (!cmdParent_) {
        addLogLine("PM: callback register failed.");
    }
}

void CDM::unregisterCommandLineCallback() {
    if (!cmdParent_) {
        return;
    }

    if (!RemoveWindowSubclass(cmdParent_, commandLineCallback, subclassId_)) {
        OutputDebugStringW(L"CDM: callback unregister failed");
    }
    cmdParent_ = nullptr;
}

bool CDM::sendPrivateMessage(const std::string& message) {
    if (!tryRestoreCommandLine(false)) {
        if (cmdEdit_) {
            addLogLine("PM: previous message pending.");
        }
        sendMessage("PM not sent. Try again.");
        return false;
    }

    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(GetForegroundWindow(), &pid);

    if (pid != GetCurrentProcessId() || tid != GetCurrentThreadId()) {
        addLogLine("PM: EuroScope GUI not focused.");
        sendMessage("PM not sent: EuroScope not focused.");
        return false;
    }

    if ((GetAsyncKeyState(VK_MENU) | GetAsyncKeyState(VK_RETURN)) & 0x8000) {
        addLogLine("PM: Alt or Enter held.");
        sendMessage("PM not sent: release Alt/Enter key.");
        return false;
    }

    HWND edit = GetFocus();

    if (privateMessageMethod == PrivateMessageMethod::Legacy ||
        (privateMessageMethod == PrivateMessageMethod::Auto && !isCommandLineEdit(edit))) {
        return sendLegacyMessage(message);
    }

    return sendDirectMessage(edit, message);
}

bool CDM::sendDirectMessage(HWND edit, const std::string& message) {
    // verify command line, store existing content
    if (!isCommandLineEdit(edit) || !readCommandLineText(edit, cmdSavedText_)) {
        addLogLine("PM: command line unavailable.");
        sendMessage("PM not sent.");
        return false;
    }

    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, message.c_str(), -1, nullptr, 0);

    if (length <= 1) {
        addLogLine("PM: invalid message.");
        sendMessage("PM not sent: invalid message.");
        return false;
    }

    pmCommand_.resize(length);

    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, message.c_str(), -1, pmCommand_.data(), length) != length) {
        addLogLine("PM: UTF-8 conversion failed.");
        sendMessage("PM not sent.");
        return false;
    }

    // remove null terminator from wstring, added by MultiByteToWideChar
    pmCommand_.resize(length - 1);

    // don't allow too many characters for the command line
    if (pmCommand_.size() > 1000) {
        pmCommand_.resize(1000);
        addLogLine("PM: message truncated");
    }

    // preserve cursor position and text selection
    SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&cmdSelectionStart_),
                 reinterpret_cast<LPARAM>(&cmdSelectionEnd_));

    std::wstring current;

    // only send if command line was successfully changed and has focus
    if (!replaceCommandLineText(edit, pmCommand_) || !readCommandLineText(edit, current) || current != pmCommand_ ||
        !isCommandLineEdit(edit)) {
        addLogLine("PM: insertion failed; message not sent.");

        if (!restoreCommandLineText(edit, cmdSavedText_, cmdSelectionStart_, cmdSelectionEnd_)) {
            addLogLine("PM: failed to restore command line.");
        }

        sendMessage("PM not sent.");
        return false;
    }

    if (!cmdParent_) {
        registerCommandLineCallback(edit);
    }

    UINT inserted = SendEnter();

    if (inserted == 0) {
        addLogLine("PM: Enter injection failed.");

        if (!restoreCommandLineText(edit, cmdSavedText_, cmdSelectionStart_, cmdSelectionEnd_)) {
            addLogLine("PM: failed to restore command line.");
        }

        sendMessage("PM not sent.");
        return false;
    }

    // Enter is processed asynchronously by EuroScope.
    // Defer restoration until the inserted command is no longer present.
    cmdEdit_ = edit;
    cmdRestoreAttempts_ = 0;

    // A partial injection may already have triggered the command.
    // Keep restore pending even though delivery is uncertain.
    if (inserted != 2) {
        addLogLine("PM: incomplete Enter injection.");
        sendMessage("PM delivery uncertain.");
        return false;
    }

    return true;
}

bool CDM::sendLegacyMessage(const std::string& message) {
    if (!TypeTextInstant(message)) {
        addLogLine("PM: legacy text input failed or incomplete.");
        sendMessage("PM not sent.");
        return false;
    }

    UINT inserted = SendEnter();

    if (inserted != 2) {
        addLogLine("PM: Enter injection failed or incomplete.");
        sendMessage(inserted == 0 ? "PM not sent." : "PM delivery uncertain.");
        return false;
    }

    return true;
}

bool CDM::tryRestoreCommandLine(bool timerTick) {
    if (!cmdEdit_) {
        return true;
    }

    HWND edit = cmdEdit_;
    std::wstring current;

    if (!isCommandLineEdit(edit) || !readCommandLineText(edit, current)) {
        cmdEdit_ = nullptr;
        addLogLine("PM: command line unavailable; restore skipped.");
        return false;
    }

    if (current == pmCommand_) {
        if (timerTick && ++cmdRestoreAttempts_ >= 3) {
            cmdEdit_ = nullptr;
            addLogLine("PM: restore timed out.");
            sendMessage("PM delivery uncertain.");
        }
        return false;
    }

    cmdEdit_ = nullptr;

    if (!current.empty()) {
        addLogLine("PM: command line changed; restore skipped.");
        return true;
    }

    if (cmdSavedText_.empty()) {
        return true;
    }

    if (!restoreCommandLineText(edit, cmdSavedText_, cmdSelectionStart_, cmdSelectionEnd_)) {
        addLogLine("PM: failed to restore command line.");
        return false;
    }

    return true;
}

LRESULT CALLBACK CDM::commandLineCallback(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR,
                                          DWORD_PTR refData) {
    CDM* pThis = reinterpret_cast<CDM*>(refData);
    if (!pThis) {
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_NCDESTROY) {
        pThis->unregisterCommandLineCallback();
    }

    try {
        if (msg == WM_COMMAND && HIWORD(wParam) == EN_UPDATE && LOWORD(wParam) == CommandLineControlId &&
            reinterpret_cast<HWND>(lParam) == pThis->cmdEdit_) {
            std::wstring current;

            if (readCommandLineText(pThis->cmdEdit_, current) && current.empty()) {
                if (!PostMessageW(hwnd, pThis->cmdRestoreMessage_, 0, 0)) {
                    pThis->addLogLine("PM: Failed to post restore message");
                }
            }
        }
    } catch (const std::exception& e) {
        OutputDebugStringA(e.what());
    } catch (...) {
        OutputDebugStringW(L"CDM PM: Unknown callback exception");
    }

    if (msg == pThis->cmdRestoreMessage_) {
        try {
            pThis->tryRestoreCommandLine(false);
        } catch (const std::exception& e) {
            OutputDebugStringA(e.what());
        } catch (...) {
            OutputDebugStringW(L"CDM PM: Unknown callback exception");
        }

        return 0;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}
