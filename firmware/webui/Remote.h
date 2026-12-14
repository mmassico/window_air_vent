// The vent on a web host, to see it and control it from anywhere. Off until it has an address and a key (console:
// remote). The vent always calls, over https, so nothing at home is open to the Internet: each call sends the state
// and the records the server doesn't have yet, and the answer may carry one command. Only the mode and the manual
// position and speed are accepted, whatever the server sends.
//
// It runs in its own task: the control never waits for the Internet. The server must speak the exchange described in
// Remote.cpp; the page itself is not part of this firmware.
#pragma once
#include "Web.h"

struct RemoteInfo
{
    bool     on;                        // an address and a key are set
    bool     ok;                        // the last call was answered
    uint32_t agoS;                      // seconds since the last answer (UINT32_MAX: none yet)
    uint32_t calls, errors;             // since boot
    uint32_t lastMs;                    // how long the last call took
    char     url[96];
    char     error[64];                 // of the last call that failed
};

void RemoteBegin(WebCommandFn onCommand);
bool RemoteOn();
void RemoteState(const char* js);       // the live state, every second; called with the web lock held
bool RemoteSet(const char* url, const char* key);   // saved in NVS; nullptr, nullptr: off
void RemoteGet(RemoteInfo* out);
