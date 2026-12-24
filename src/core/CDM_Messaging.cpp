// Pilot-messaging helpers: raw Windows SendInput keystroke injection (static helpers) and the
// ATFCM/CDM private-message senders + isEvSlot. This is the final block of CDMSingle.cpp.
// Moved verbatim out of CDMSingle.cpp. See src/core/CDMGlobals.hpp for the shared-state rationale.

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
static void TypeTextInstant(const std::string& text) {
    // Press + and Escape first
    INPUT plusDown{};
    plusDown.type = INPUT_KEYBOARD;
    plusDown.ki.wVk = VK_OEM_PLUS;

    INPUT plusUp = plusDown;
    plusUp.ki.dwFlags = KEYEVENTF_KEYUP;

    SendInput(1, &plusDown, sizeof(INPUT));
    SendInput(1, &plusUp, sizeof(INPUT));

    INPUT escDown{};
    escDown.type = INPUT_KEYBOARD;
    escDown.ki.wVk = VK_ESCAPE;

    INPUT escUp = escDown;
    escUp.ki.dwFlags = KEYEVENTF_KEYUP;

    SendInput(1, &escDown, sizeof(INPUT));
    SendInput(1, &escUp, sizeof(INPUT));

    // Convert to UTF-16
    int wlen = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return;

    std::vector<wchar_t> wbuf((size_t)wlen);
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wbuf.data(), wlen);

    // Each character needs 2 INPUT events (down + up)
    std::vector<INPUT> inputs;
    inputs.reserve((wlen - 1) * 2);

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

    SendInput((UINT)inputs.size(), inputs.data(), sizeof(INPUT));
}

static constexpr int CommandLineControlId = 1003;

static bool isPnEdit(HWND edit) {
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(GetForegroundWindow(), &pid);

    wchar_t cls[32]{};

    return edit && GetFocus() == edit && pid == GetCurrentProcessId() && tid == GetCurrentThreadId() &&
           GetDlgCtrlID(edit) == CommandLineControlId && GetClassNameW(edit, cls, 32) != 0 &&
           _wcsicmp(cls, L"Edit") == 0;
}

static bool readPnText(HWND edit, std::wstring& text) {
    wchar_t buffer[4096]{};

    SetLastError(0);
    int length = GetWindowTextW(edit, buffer, 4096);

    if ((length == 0 && GetLastError() != 0) || length >= 4095) {
        return false;
    }

    text.assign(buffer, length);
    return true;
}

static void replacePnText(HWND edit, const std::wstring& text) {
    SendMessageW(edit, EM_SETSEL, 0, -1);
    SendMessageW(edit, EM_REPLACESEL, false, reinterpret_cast<LPARAM>(text.c_str()));
}

static bool restorePnText(HWND edit, const std::wstring& text, DWORD start, DWORD end) {
    if (!isPnEdit(edit)) {
        return false;
    }

    replacePnText(edit, text);
    SendMessageW(edit, EM_SETSEL, start, end);

    std::wstring current;
    return readPnText(edit, current) && current == text;
}

bool CDM::sendPrivateMessage(const std::string& message) {
    if (pnEdit_) {
        addLogLine("PM: previous message still pending");
        return false;
    }

    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(GetForegroundWindow(), &pid);

    if (pid != GetCurrentProcessId() || tid != GetCurrentThreadId()) {
        sendMessage("PM: EuroScope not in focus.");
        return false;
    }

    if ((GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_MENU) |
         GetAsyncKeyState(VK_RETURN)) &
        0x8000) {
        sendMessage("PM: modifier or Enter held.");
        return false;
    }

    HWND edit = GetFocus();

    if (privateMessageMethod == PrivateMessageMethod::Legacy ||
        (privateMessageMethod == PrivateMessageMethod::Auto && !isPnEdit(edit))) {
        TypeTextInstant(message);
        return SendEnter() == 2;
    }

    if (!isPnEdit(edit) || !readPnText(edit, pnSaved_)) {
        sendMessage("PM: command line not found or unreadable");
        return false;
    }

    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, message.c_str(), -1, nullptr, 0);

    if (length <= 1 || length >= 4096) {
        sendMessage("PM: invalid message or message too long");
        return false;
    }

    pnCommand_.resize(length);

    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, message.c_str(), -1, pnCommand_.data(), length) != length) {
        sendMessage("PM: UTF-8 conversion failed");
        return false;
    }

    pnCommand_.resize(length - 1);

    SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&pnSelectionStart_),
                 reinterpret_cast<LPARAM>(&pnSelectionEnd_));
    replacePnText(edit, pnCommand_);

    std::wstring current;

    if (!readPnText(edit, current) || current != pnCommand_ || !isPnEdit(edit)) {
        if (!restorePnText(edit, pnSaved_, pnSelectionStart_, pnSelectionEnd_)) {
            sendMessage("PM: restore failed");
        }

        sendMessage("PM: insertion failed; message not sent.");
        return false;
    }

    UINT inserted = SendEnter();

    if (inserted == 0) {
        if (!restorePnText(edit, pnSaved_, pnSelectionStart_, pnSelectionEnd_)) {
            sendMessage("PM: restore failed");
        }

        sendMessage("PM: Enter injection failed");
        return false;
    }

    pnEdit_ = edit;
    pnRestoreAttempts_ = 0;

    if (inserted != 2) {
        sendMessage("PM: incomplete Enter injection; delivery uncertain");
        return false;
    }

    return true;
}

void CDM::sendAtfcmPrivateMessageToPilotCon(std::vector<std::string> flight) {
    for (int i = 0; i < (int)relevantFlights.size(); i++) {
        if (relevantFlights[i][0] == flight[0]) relevantFlights[i][11] = "true";
    }

    runDetachedTask(&CDM::sendAtfcmPrivateMessageToPilot, flight);
}

bool CDM::sendAtfcmPrivateMessageToPilot(std::vector<std::string> flight) {
    string callsign = "";
    bool correctPosition = false;
    if (ControllerMyself().IsValid()) {
        if (ControllerMyself().IsController()) {
            callsign = ControllerMyself().GetCallsign();
            if (callsign.size() > 3) {
                if (callsign.find("_DEL") != string::npos || callsign.find("_GND") != string::npos ||
                    callsign.find("_RMP") != string::npos || callsign.find("_DEP") != string::npos ||
                    callsign.find("_TWR") != string::npos || callsign.find("_APP") != string::npos ||
                    callsign.find("_CTR") != string::npos || callsign.find("_FMP") != string::npos) {
                    correctPosition = true;
                }
            }
        }
    }

    if (!correctPosition) {
        sendMessage("You are not in a position able to send ATFCM messages to pilots.");
        return false;
    }
    runDetachedTask(&CDM::setCdmSts, flight[0], "ATFCMINFORMED/1");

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
        return false;
    }

    message = ".msg " + flight[0] + " " + message;
    TypeTextInstant(message);
    SendEnter();

    return true;
}

void CDM::sendCdmMessageToPilot(string callsign) {
    string position = "";
    bool correctPosition = false;
    if (ControllerMyself().IsValid()) {
        if (ControllerMyself().IsController()) {
            position = ControllerMyself().GetCallsign();
            if (position.size() > 3) {
                if (position.find("_DEL") != string::npos || position.find("_GND") != string::npos ||
                    position.find("_RMP") != string::npos || position.find("_DEP") != string::npos ||
                    position.find("_TWR") != string::npos || position.find("_APP") != string::npos ||
                    position.find("_CTR") != string::npos || position.find("_FMP") != string::npos) {
                    correctPosition = true;
                }
            }
        }
    }

    if (!correctPosition) {
        sendMessage("You are not in a position able to send CDM messages to pilots.");
    }
    bool found = false;
    for (string flt : messagesSent) {
        if (flt == callsign) {
            found = true;
        }
    }
    if (!found) {
        messagesSent.push_back(callsign);
    }

    string msg = ".msg " + callsign + " " + pm_message;

    runDetachedTask(&CDM::setCdmSts, callsign, "INFORMED/1");

    runDetachedTask(&CDM::sendCdmPrivateMessageToPilot, msg);
}

bool CDM::sendCdmPrivateMessageToPilot(string message) {
    TypeTextInstant(message);
    SendEnter();

    return true;
}

bool CDM::isEvSlot(string callsign) {
    for (size_t i = 0; i < evCtots.size(); i++) {
        if (evCtots[i][0] == callsign && evCtots[i][1] != "") {
            return true;
        }
    }
    return false;
}

void CDM::OnTimer(int) {
    if (!pnEdit_) return;

    HWND edit = pnEdit_;
    std::wstring current;

    if (!isPnEdit(edit) || !readPnText(edit, current)) {
        pnEdit_ = nullptr;
        sendMessage("PM: command line unavailable; restoration skipped.");
        return;
    }

    if (current == pnCommand_) {
        if (++pnRestoreAttempts_ >= 3) {
            pnEdit_ = nullptr;
            sendMessage("PM: restoration timed out.");
        }
        return;
    }

    pnEdit_ = nullptr;

    if (!current.empty()) {
        sendMessage("PM: command line changed; restoration skipped.");
        return;
    }

    if (!restorePnText(edit, pnSaved_, pnSelectionStart_, pnSelectionEnd_)) {
        sendMessage("PM: failed to restore command line.");
    }
}
