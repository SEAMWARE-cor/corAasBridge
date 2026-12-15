#ifndef AAS_PUSH_H_
#define AAS_PUSH_H_

//
// FILE            aasPush.h
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Push, opt-in, per Bridge: the change events its AAS server publishes to an MQTT broker, subscribed to - each event
// about a submodel makes the AssetChannels that have it read at once, instead of at their next poll. Polling
// goes on: an event missed, or the connection lost, costs at most a pollInterval.
//
// Two servers' events: Eclipse BaSyx's (its mqtt feature, sm-repository/<repo>/submodels/...) and FA³ST
// Service's (MessageBusMqtt, events/<Event>Message, its default topicPrefix). libmosquitto, its own thread;
// the connection retried (1 s to 30 s). mqtts: TLS - the broker's certificate verified against caFile (else the
// system's CAs) unless insecure, clientCert/clientKey the plugin's own; a username and password if given.
//
#include <stdbool.h>                                  // bool

#include "aasBridge.h"                                // AasConn



// -----------------------------------------------------------------------------
//
// AasPush - a Bridge's MQTT client (aasPushStart)
//
typedef struct AasPush AasPush;



// -----------------------------------------------------------------------------
//
// AasPushConfig - the "push" member: url mqtt[s]://<host>[:<port>], the rest optional (NULL, false)
//
typedef struct AasPushConfig
{
  const char*  url;
  const char*  username;
  const char*  password;
  const char*  caFile;
  bool         insecure;
  const char*  clientCert;
  const char*  clientKey;                             // NULL: in clientCert's file
  const char*  clientId;                              // NULL: coraine-aas-<8 hex digits>, random
} AasPushConfig;



// -----------------------------------------------------------------------------
//
// aasPushStart - url: mqtt://<host>[:<port>] (1883), mqtts://<host>[:<port>] (8883); an event about a submodel
// makes connP's AssetChannels that have it read at once. tag: the log lines' prefix ("aas", "aas '<alias>'").
// The client (connected or not - it is retried); NULL: why not in whyBuf (a malformed url, a file TLS cannot use)
//
extern AasPush* aasPushStart(const AasPushConfig* cP, AasConn* connP, const char* tag, char* whyBuf, int whyLen);



// -----------------------------------------------------------------------------
//
// aasPushStop - disconnected, the thread joined, pP gone: no event after it returns (NULL: nothing)
//
extern void aasPushStop(AasPush* pP);

#endif  // AAS_PUSH_H_
