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

static void replaceCommandLineText(HWND edit, const std::wstring& text) {
    SendMessageW(edit, EM_SETSEL, 0, -1);
    SendMessageW(edit, EM_REPLACESEL, false, reinterpret_cast<LPARAM>(text.c_str()));
}

static bool restoreCommandLineText(HWND edit, const std::wstring& text, DWORD start, DWORD end) {
    if (!isCommandLineEdit(edit)) {
        return false;
    }

    replaceCommandLineText(edit, text);
    SendMessageW(edit, EM_SETSEL, start, end);

    std::wstring current;
    return readCommandLineText(edit, current) && current == text;
}

bool CDM::sendPrivateMessage(const std::string& message) {
    if (!restorePendingPm(false)) {
        if (cmdEdit_) {
            addLogLine("PM: previous message pending.");
            sendMessage("PM not sent. Try again.");
        }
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
        if (!TypeTextInstant(message)) {
            addLogLine("PM: legacy text input failed or incomplete.");
            sendMessage("PM not sent.");
            return false;
        }

        UINT inserted = SendEnter();
        if (inserted != 2) {
            addLogLine("PM: legacy Enter injection failed or incomplete.");
            sendMessage(inserted == 0 ? "PM not sent." : "PM delivery uncertain.");
            return false;
        }
        return true;
    }

    if (!isCommandLineEdit(edit) || !readCommandLineText(edit, cmdSavedText_)) {
        addLogLine("PM: command line unavailable.");
        sendMessage("PM not sent.");
        return false;
    }

    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, message.c_str(), -1, nullptr, 0);

    if (length <= 1 || length >= 4096) {
        addLogLine("PM: invalid message or message too long.");
        sendMessage("PM not sent: invalid message.");
        return false;
    }

    pmCommand_.resize(length);

    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, message.c_str(), -1, pmCommand_.data(), length) != length) {
        addLogLine("PM: UTF-8 conversion failed.");
        sendMessage("PM not sent.");
        return false;
    }

    pmCommand_.resize(length - 1);

    SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&cmdSelectionStart_),
                 reinterpret_cast<LPARAM>(&cmdSelectionEnd_));
    replaceCommandLineText(edit, pmCommand_);

    std::wstring current;

    if (!readCommandLineText(edit, current) || current != pmCommand_ || !isCommandLineEdit(edit)) {
        addLogLine("PM: insertion failed; message not sent.");

        if (!restoreCommandLineText(edit, cmdSavedText_, cmdSelectionStart_, cmdSelectionEnd_)) {
            addLogLine("PM: failed to restore command line.");
            sendMessage("PM not sent; input not restored.");
        } else {
            sendMessage("PM not sent.");
        }
        return false;
    }

    UINT inserted = SendEnter();

    if (inserted == 0) {
        addLogLine("PM: Enter injection failed.");

        if (!restoreCommandLineText(edit, cmdSavedText_, cmdSelectionStart_, cmdSelectionEnd_)) {
            addLogLine("PM: failed to restore command line.");
            sendMessage("PM not sent; input not restored.");
        } else {
            sendMessage("PM not sent.");
        }
        return false;
    }

    cmdEdit_ = edit;
    cmdRestoreAttempts_ = 0;

    if (inserted != 2) {
        addLogLine("PM: incomplete Enter injection.");
        sendMessage("PM delivery uncertain.");
        return false;
    }

    return true;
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

    if (!sendPrivateMessage(message)) {
        return false;
    }

    for (auto& row : relevantFlights) {
        if (row[0] == flight[0]) {
            row[11] = "true";
            break;
        }
    }

    runDetachedTask(&CDM::setCdmSts, flight[0], "ATFCMINFORMED/1");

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

bool CDM::restorePendingPm(bool timerTick) {
    if (!cmdEdit_) return true;

    HWND edit = cmdEdit_;
    std::wstring current;

    if (!isCommandLineEdit(edit) || !readCommandLineText(edit, current)) {
        cmdEdit_ = nullptr;
        addLogLine("PM: command line unavailable; restoration skipped.");
        if (!cmdSavedText_.empty()) sendMessage("Previous input not restored.");
        return false;
    }

    if (current == pmCommand_) {
        if (timerTick && ++cmdRestoreAttempts_ >= 3) {
            cmdEdit_ = nullptr;
            addLogLine("PM: restoration timed out.");
            sendMessage(cmdSavedText_.empty() ? "PM delivery uncertain."
                                              : "PM delivery uncertain; input not restored.");
        }
        return false;
    }

    cmdEdit_ = nullptr;

    if (!current.empty()) {
        addLogLine("PM: command line changed; restoration skipped.");
        if (!cmdSavedText_.empty()) sendMessage("Previous input not restored.");
        return true;
    }

    if (!restoreCommandLineText(edit, cmdSavedText_, cmdSelectionStart_, cmdSelectionEnd_)) {
        addLogLine("PM: failed to restore command line.");
        if (!cmdSavedText_.empty()) sendMessage("Previous input not restored.");
        return false;
    }

    return true;
}

void CDM::OnTimer(int) { restorePendingPm(true); }
