#ifndef TEST_AASTEST_H_
#define TEST_AASTEST_H_

//
// FILE            aasTest.h
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// What the unit tests share: an AAS server on a port of its own that answers what the test says, and the plugin
// registered and started as the broker does it
//
#include <stdbool.h>                                  // bool

#include "corBase/corUnitTest.h"                      // COR_TEST, COR_CHECK*
#include "corBridge/BridgeDriver.h"                   // BridgeDriver
#include "corBridge/bridgeTestBroker.h"               // testBroker, testBrokerSaid, testBrokerAwait



// -----------------------------------------------------------------------------
//
// The server - 127.0.0.1:serverPort, one connection at a time
//
// serverAnswers  the answer to a request, "GET /shells/Uw", as often as it comes - until it is given another one.
//                With none: 404
// serverRaw      the next response, whatever the request, byte by byte - before any of serverAnswers. HOLD at its end: the
//                connection is left open, until the client has closed it (CUT: closed with no TLS goodbye)
// serverAsked    the requests so far, a line each: "PATCH /submodels/TQ/... 300"; serverHead: the last one's head
// serverHook     called with each request, before it is answered
//
#define HOLD "\1"
#define CUT  "\2"

extern int         serverPort;
extern char        serverUrl[64];                     // "http://127.0.0.1:<port>" - https://localhost:<port> with TLS
extern char        serverPem[64];                     // with TLS: a file with its certificate and its key
extern void      (*serverHook)(const char* request);

extern void        serverStart(bool tls);
extern void        serverEnd(void);
extern void        serverAnswers(const char* request, int status, const char* body);
extern void        serverRaw(const char* raw);
extern const char* serverAsked(void);
extern void        serverForget(void);                // what was asked
extern const char* serverHead(void);
extern bool        serverAwait(const char* text, int times, int timeoutMs);



// -----------------------------------------------------------------------------
//
// The plugin - "driver" once driverStart is called: bridgeRegister, and init with a file that holds config, a printf
// format given serverUrl as often as it wants
//
#define SERVER "{ \"aas\": { \"server\": { \"url\": \"%s\" } } }"
#define FAST   "[{\"key\":\"pollInterval\",\"value\":\"PT0.1S\"}]"

extern BridgeDriver  driver;
extern int           driverStart(const char* config);
extern int           assetAdd(const char* endpoint, BridgeDirection direction, const char* info);



// -----------------------------------------------------------------------------
//
// No memory, one kind at a time: while a mock is set to it
//
extern const char*  noCopyOf;                         // noCopy, a strdup mock: NULL for a text that has this in it
extern char*        noCopy(const char* s);
extern size_t       noMemoryFrom, noMemoryTo;         // noMemory, a malloc mock: NULL for a size from .. to
extern void*        noMemory(size_t size);

#endif  // TEST_AASTEST_H_
