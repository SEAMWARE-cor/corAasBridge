//
// FILE            aasRegister.c
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
//
// The aas bridge - the SEAM: what the broker calls, and the one symbol it looks for (bridgeRegister).
// The contract is corBridge's BridgeDriver.h (broker -> plugin) and BridgeBroker.h (plugin -> broker).
//
// An Asset Administration Shell server (the AAS HTTP/REST API, IDTA Part 2) as AssetChannels: an
// AssetChannel's endpoint is a shell's id, or a submodel's - its model the shell, its submodels and their
// elements (aasModel.h), read again every pollInterval (aasBridge.h). With "channelDirection": "both" a
// written attribute is the element's new $value. An Operation is a service the bridge executes
// (aas+http[s]://...). A Channel or a DataChannel is refused - this bridge carries AssetChannels only.
//
#include <ctype.h>                                    // isdigit
#include <pthread.h>                                  // pthread_rwlock_*
#include <stdbool.h>                                  // bool
#include <stdint.h>                                   // int64_t
#include <stdio.h>                                    // fopen, fread, fseek, ftell, snprintf
#include <stdlib.h>                                   // malloc, free, getenv, strtod
#include <string.h>                                   // strcmp, strncmp

#include "corLog/corLog.h"                            // COR_E, COR_W
#include "corAlloc/CorAlloc.h"                        // CorAlloc
#include "corAlloc/corAllocBufferInit.h"              // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"             // corAllocBufferReset
#include "corJson/CorJson.h"                          // CorJson
#include "corJson/corJsonCreate.h"                    // corJsonCreate
#include "corJson/corJsonParse.h"                     // corJsonParse
#include "corTree/CorNode.h"                          // CorNode
#include "corTree/corTreeLookup.h"                    // corTreeLookup

#include "corBridge/BridgeDriver.h"                   // BridgeDriver, BridgeChannelKind, BridgeDirection
#include "corBridge/BridgeBroker.h"                   // BridgeBroker, BRIDGE_*

#include "aasHttp.h"                                  // AasTarget, AasTls, aasTargetInit, aasOauth2*, aasHttpVersion
#include "aasBridge.h"                                // aasBridge*, aasEndpoint*, aasPublish, ...
#include "aasPush.h"                                  // aasPushStart, aasPushStop



//
// POLL_MS_DEFAULT - a model read again every 10 s, unless the channel's pollInterval says otherwise
// POLL_MS_MIN     - and never more often than every 100 ms
// POLL_MS_MAX     - nor less often than once a year
//
#define POLL_MS_DEFAULT  10000
#define POLL_MS_MIN      100
#define POLL_MS_MAX      (366 * 24 * 3600 * 1000LL)



//
// NO_MEMORY, NO_START - why a link cannot be made that is not its configuration's fault
//
#define NO_MEMORY        "out of memory"
#define NO_START         "the plugin's threads could not be started, or out of memory"



//
// The broker's side of the seam - kept from init() until close()
//
static const BridgeBroker* hostP = NULL;



// -----------------------------------------------------------------------------
//
// AasLink - one Bridge's: its connection (the threads, the AssetChannels), its push client, its servers' targets
// and its OAuth2 client
//
typedef struct AasLink
{
  AasConn*     connP;
  AasPush*     pushP;
  AasTargets*  targetsP;
  AasOauth*    oauthP;
} AasLink;



// -----------------------------------------------------------------------------
//
// The Bridges: the plugin's own (alias "aas", from the --bridgeConfig file - NULL: the file names no server) and
// those made over the broker's API (bridgeAdd, bridge ABI 17), each its own link
//
// A Bridge made over the API is an AasBridge - the handle the broker keeps. A PATCH (bridgeUpdate) swaps its link.
// The broker lets no call into the instance through while it does, but an Operation finds its Bridge by its URL
// (aasServes), not through the broker's instance: bridgeLock - held shared while an invocation is queued,
// exclusive while a Bridge is added, its link swapped or the Bridge removed.
//
typedef struct AasBridge
{
  char*              alias;
  AasLink*           linkP;
  struct AasBridge*  next;
} AasBridge;

static AasLink*          fileLink   = NULL;
static AasBridge*        bridgeList = NULL;
static pthread_rwlock_t  bridgeLock = PTHREAD_RWLOCK_INITIALIZER;



// -----------------------------------------------------------------------------
//
// configLoad - the whole --bridgeConfig file, NUL-terminated; malloc'd. NULL: not readable
//
static char* configLoad(const char* path)
{
  FILE* fP = fopen(path, "r");
  if (fP == NULL)
    return NULL;

  char* text = NULL;
  long  size = (fseek(fP, 0, SEEK_END) == 0) ? ftell(fP) : -1;

  if ((size >= 0) && (fseek(fP, 0, SEEK_SET) == 0) && ((text = malloc(size + 1)) != NULL))
  {
    if (fread(text, 1, size, fP) == (size_t) size)
      text[size] = 0;
    else
    {
      free(text);
      text = NULL;
    }
  }

  fclose(fP);
  return text;
}



// -----------------------------------------------------------------------------
//
// stringOf - a string member of objectP, NULL if none (or not a string)
//
static const char* stringOf(CorNode* objectP, const char* name)
{
  CorNode* nodeP = corTreeLookup(objectP, name);

  return ((nodeP != NULL) && (nodeP->type == CorString)) ? nodeP->value.s : NULL;
}



// -----------------------------------------------------------------------------
//
// linkClose - push first (an event reads the connection's endpoints), then the connection, then what its targets use.
// why: the reason an invocation still queued fails (aasBridgeClose); NULL - the plugin's close
//
static void linkClose(AasLink* lP, const char* why)
{
  if (lP == NULL)
    return;

  aasPushStop(lP->pushP);
  aasBridgeClose(lP->connP, why);
  aasTargetsRelease(lP->targetsP);
  aasOauth2Release(lP->oauthP);
  free(lP);
}



// -----------------------------------------------------------------------------
//
// linkOpen - a Bridge's link, from its "server", "registry" and "push" (members of aasP): the file's "aas" member,
// or a Bridge's bridgeOptions:
//
//   { "server": { "url": "https://aas.acme.example/api/v3.0", "authorizationEnv": "AAS_AUTHORIZATION",
//                 "caFile": "/etc/aas/ca.pem" },
//     "registry": { "url": "https://registry.acme.example/api/v3.0" },
//     "push": { "url": "mqtts://mqtt.acme.example", "usernameEnv": "AAS_MQTT_USER", "passwordEnv": "AAS_MQTT_PASSWORD",
//               "caFile": "/etc/aas/mqtt-ca.pem" } }
//
// "authorizationEnv" names the environment variable that holds the Authorization header's value ("Bearer ...")
// - a credential is never in the file. Or "oauth2": { "tokenUrl", "clientId", "clientSecretEnv", "scope" } -
// an access token by the client credentials grant, the secret in the environment variable clientSecretEnv
// names. No "caFile": the system's CA certificates; "insecure": true, the server's certificate is not
// verified. "clientCert" (and "clientKey", unless the key is in clientCert's file): the plugin's own
// certificate, for a server that asks for one (mutual TLS) - the token endpoint is reached with the same.
// "registry": an AAS registry (IDTA-01002's /shell-descriptors) - where a shell and its submodels are read
// from. The credentials and the certificate go only to server.url's host (scheme, host and port): to the
// registry, and to a server it names, only if it is that host. "push": the MQTT broker the server publishes its
// change events to (BaSyx's, FA³ST's) - each event about a submodel makes its AssetChannels read at once. Its
// own credentials, from the environment (usernameEnv, passwordEnv) and its own TLS (mqtts: caFile, insecure,
// clientCert, clientKey) - the AAS server's never go to it.
//
// name: the Bridge's alias, tag its log lines' prefix. NULL: why in whyBuf
//
static AasLink* linkOpen(const char* name, const char* tag, CorNode* aasP, char* whyBuf, int whyLen)
{
  const char*   why       = NULL;
  const char*   auth      = NULL;
  AasTls        tls       = { NULL, false, NULL, NULL };
  AasTarget     target;
  bool          targetUp  = false;
  AasTarget*    registryP = NULL;
  AasPushConfig push      = { NULL, NULL, NULL, NULL, false, NULL, NULL, NULL };
  AasLink*      lP        = calloc(1, sizeof(AasLink));
  CorNode*      serverP   = corTreeLookup(aasP, "server");

  whyBuf[0] = 0;

  if ((lP == NULL) || ((lP->targetsP = aasTargetsCreate()) == NULL))
    why = NO_MEMORY;
  else if ((serverP == NULL) || (serverP->type != CorObject))
    why = "server - { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" }, where the AAS API is";
  else
  {
    CorNode*    insecureP = corTreeLookup(serverP, "insecure");
    CorNode*    oauthP    = corTreeLookup(serverP, "oauth2");
    const char* url       = stringOf(serverP, "url");
    const char* authEnv   = stringOf(serverP, "authorizationEnv");

    tls.insecure   = (insecureP != NULL) && (insecureP->type == CorBoolean) && (insecureP->value.b == true);
    tls.caFile     = stringOf(serverP, "caFile");
    tls.clientCert = stringOf(serverP, "clientCert");
    tls.clientKey  = stringOf(serverP, "clientKey");

    if (authEnv != NULL)
      auth = getenv(authEnv);

    if (url == NULL)
      why = "server.url - http[s]://<host>[:<port>][/<base path>], where the AAS API is";
    else if ((authEnv != NULL) && (auth == NULL))
      why = "server.authorizationEnv names an environment variable that is not set";
    else if ((authEnv != NULL) && (oauthP != NULL))
      why = "server.authorizationEnv and server.oauth2 - one of them";
    else if ((tls.clientKey != NULL) && (tls.clientCert == NULL))
      why = "server.clientKey without server.clientCert";
    else if ((tls.clientCert != NULL) && (strncmp(url, "https://", 8) != 0))
      why = "server.clientCert - the url is not https";
    else if ((oauthP != NULL) && (oauthP->type != CorObject))
      why = "server.oauth2 - { \"tokenUrl\", \"clientId\", \"clientSecretEnv\", \"scope\" }";
    else if (oauthP != NULL)
    {
      const char* tokenUrl  = stringOf(oauthP, "tokenUrl");
      const char* clientId  = stringOf(oauthP, "clientId");
      const char* secretEnv = stringOf(oauthP, "clientSecretEnv");
      const char* secret    = (secretEnv != NULL) ? getenv(secretEnv) : NULL;

      if ((tokenUrl == NULL) || (clientId == NULL) || (secretEnv == NULL))
        why = "server.oauth2 needs tokenUrl, clientId and clientSecretEnv";
      else if (secret == NULL)
        why = "server.oauth2.clientSecretEnv names an environment variable that is not set";
      else
        why = aasOauth2Init(&lP->oauthP, tokenUrl, clientId, secret, stringOf(oauthP, "scope"), &tls);
    }

    if ((why == NULL) && ((why = aasTargetInit(&target, url, auth, &tls)) == NULL))
    {
      target.oauthP = lP->oauthP;
      targetUp      = true;

      if (aasTargetsHome(lP->targetsP, &target, &tls) == false)
        why = NO_MEMORY;
    }

    CorNode* registryNodeP = corTreeLookup(aasP, "registry");
    CorNode* pushNodeP     = corTreeLookup(aasP, "push");

    if ((why == NULL) && (pushNodeP != NULL) && (((pushNodeP->type != CorObject) || ((push.url = stringOf(pushNodeP, "url")) == NULL))))
      why = "push - { \"url\": \"mqtt[s]://<host>[:<port>]\" }, the MQTT broker the AAS server publishes its events to";
    else if ((why == NULL) && (pushNodeP != NULL))
    {
      CorNode*    pInsecureP  = corTreeLookup(pushNodeP, "insecure");
      const char* userEnv     = stringOf(pushNodeP, "usernameEnv");
      const char* passwordEnv = stringOf(pushNodeP, "passwordEnv");

      push.username   = (userEnv     != NULL) ? getenv(userEnv)     : NULL;
      push.password   = (passwordEnv != NULL) ? getenv(passwordEnv) : NULL;
      push.caFile     = stringOf(pushNodeP, "caFile");
      push.insecure   = (pInsecureP != NULL) && (pInsecureP->type == CorBoolean) && (pInsecureP->value.b == true);
      push.clientCert = stringOf(pushNodeP, "clientCert");
      push.clientKey  = stringOf(pushNodeP, "clientKey");
      push.clientId   = stringOf(pushNodeP, "clientId");

      if ((userEnv != NULL) && (push.username == NULL))
        why = "push.usernameEnv names an environment variable that is not set";
      else if ((passwordEnv != NULL) && (push.password == NULL))
        why = "push.passwordEnv names an environment variable that is not set";
    }

    if ((why == NULL) && (registryNodeP != NULL))
    {
      const char* registryUrl = (registryNodeP->type == CorObject) ? stringOf(registryNodeP, "url") : NULL;

      if (registryUrl == NULL)
        why = "registry - { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" }, where the AAS registry is";
      else if ((registryP = aasTargetOf(lP->targetsP, registryUrl, whyBuf, whyLen)) == NULL)
      {
        char reason[500];

        snprintf(reason, sizeof(reason), "%s", whyBuf);
        if (strcmp(reason, NO_MEMORY) != 0)
          snprintf(whyBuf, whyLen, "registry.url - %s", reason);
        why = whyBuf;
      }
    }
  }

  if (why == NULL)
  {
    targetUp = false;                                 // the connection's now, released with it

    if ((lP->connP = aasBridgeOpen(name, tag, &target, lP->targetsP, registryP, auth, &tls, hostP)) == NULL)
      why = NO_START;
    else if ((push.url != NULL) && ((lP->pushP = aasPushStart(&push, lP->connP, tag, whyBuf, whyLen)) == NULL))
      why = whyBuf;
  }

  if (targetUp == true)
    aasTargetRelease(&target);

  if (why == NULL)
    return lP;

  if (why != whyBuf)
    snprintf(whyBuf, whyLen, "%s", why);

  linkClose(lP, NULL);
  return NULL;
}



// -----------------------------------------------------------------------------
//
// aasInit - the plugin's own Bridge, from the --bridgeConfig file's member of this plugin: { "aas": { "server",
// "registry", "push" (linkOpen), "ngsild": { "assetChannels": { "<shell id>": { "entities": "natural", ... } } } } }.
// No "server": no connection of the plugin's own - its Bridges are made over the broker's API (bridgeAdd), and an
// AssetChannel of the file's is refused, saying so
//
static int aasInit(const char* configFile, const BridgeBroker* brokerP)
{
  CorAlloc    ka;
  CorJson     cj;
  char        buf[16 * 1024];
  char        why[600];
  CorNode*    aasP = NULL;
  char*       text = (configFile != NULL) ? configLoad(configFile) : NULL;
  int         r    = BRIDGE_OK;

  hostP = brokerP;

  corAllocBufferInit(&ka, buf, sizeof(buf), 16 * 1024, NULL, "aas config");
  corJsonCreate(&cj, &ka);

  if (text != NULL)
  {
    CorNode* rootP = corJsonParse(&cj, text);         // valid JSON: the broker has parsed the same file

    aasP = (rootP != NULL) ? corTreeLookup(rootP, "aas") : NULL;
  }

  if ((text == NULL) && (configFile != NULL))
  {
    COR_E("aas: the bridge configuration, '%s', cannot be read", configFile);
    r = BRIDGE_ERR;
  }
  else if ((aasP != NULL) && (aasP->type == CorObject) && (corTreeLookup(aasP, "server") != NULL))
  {
    if ((fileLink = linkOpen("aas", "aas", aasP, why, sizeof(why))) == NULL)
    {
      COR_E("aas: %s", why);
      r = BRIDGE_BAD_INPUT;
    }
  }
  else if ((aasP != NULL) && (aasP->type == CorObject) && ((corTreeLookup(aasP, "registry") != NULL) || (corTreeLookup(aasP, "push") != NULL)))
  {
    COR_E("aas: registry and push - for the server of \"aas\": { \"server\": { \"url\" } }, which is not there");
    r = BRIDGE_BAD_INPUT;
  }
  else
    COR_V("aas: no \"server\" in the bridge configuration - only Bridges made over the API carry AssetChannels");

  corAllocBufferReset(&ka, false);                    // nothing parsed here is kept: the bridge has copies
  free(text);

  return r;
}



// -----------------------------------------------------------------------------
//
// aasClose - must not return until no thread of the plugin can call the broker. The broker has brought every
// Bridge made over its API down already (bridgeDel); any left are closed here
//
static void aasClose(void)
{
  linkClose(fileLink, NULL);
  fileLink = NULL;

  pthread_rwlock_wrlock(&bridgeLock);
  AasBridge* listP = bridgeList;
  bridgeList = NULL;
  pthread_rwlock_unlock(&bridgeLock);

  while (listP != NULL)
  {
    AasBridge* nextP = listP->next;

    linkClose(listP->linkP, NULL);
    free(listP->alias);
    free(listP);
    listP = nextP;
  }

  hostP = NULL;
}



// -----------------------------------------------------------------------------
//
// durationMs - an ISO 8601 duration of hours, minutes and seconds ("PT5S", "PT0.5S", "PT1M30S") in ms; -1: not one
//
static int64_t durationMs(const char* s)
{
  if ((s[0] != 'P') || (s[1] != 'T') || (s[2] == 0))
    return -1;

  double ms   = 0;
  char   last = 0;

  for (s = &s[2]; *s != 0; )
  {
    char*  end;
    double n = (isdigit((unsigned char) *s) != 0) ? strtod(s, &end) : -1;   // no sign, no "inf", no "nan"

    if (n < 0)
      return -1;

    char unit = *end;

    if      ((unit == 'H') && (last == 0))                   ms += n * 3600000;
    else if ((unit == 'M') && ((last == 0) || (last == 'H'))) ms += n * 60000;
    else if ((unit == 'S') && (last != 'S'))                 ms += n * 1000;
    else
      return -1;

    last = unit;
    s    = end + 1;
  }

  return (ms <= POLL_MS_MAX) ? (int64_t) ms : -1;
}



// -----------------------------------------------------------------------------
//
// pollOf - the channel's pollInterval, from channelInfo - JSON text, [ { "key", "value" } ], or NULL. A key
// this bridge does not take is refused (-1, *whyP); 0: out of memory
//
static int64_t pollOf(const char* info, const char** whyP)
{
  if (info == NULL)
    return POLL_MS_DEFAULT;

  CorAlloc ka;
  CorJson  cj;
  char     buf[4096];
  int64_t  pollMs = POLL_MS_DEFAULT;

  char*    copy   = strdup(info);

  if (copy == NULL)
    return 0;

  corAllocBufferInit(&ka, buf, sizeof(buf), 8 * 1024, NULL, "aas channelInfo");
  corJsonCreate(&cj, &ka);

  CorNode* listP = corJsonParse(&cj, copy);

  for (CorNode* itemP = ((listP != NULL) && (listP->type == CorArray)) ? listP->value.head : NULL; itemP != NULL; itemP = itemP->next)
  {
    const char* key   = (itemP->type == CorObject) ? stringOf(itemP, "key")   : NULL;
    const char* value = (itemP->type == CorObject) ? stringOf(itemP, "value") : NULL;

    if ((key != NULL) && (strcmp(key, "pollInterval") == 0))
    {
      pollMs = (value != NULL) ? durationMs(value) : -1;

      if (pollMs < POLL_MS_MIN)
      {
        *whyP  = "channelInfo pollInterval is an ISO 8601 duration of at least 0.1 s and at most a year - PT5S, PT0.5S, PT1M";
        pollMs = -1;
        break;
      }
    }
    else
    {
      *whyP  = "the aas bridge takes one channelInfo key: pollInterval";
      pollMs = -1;
      break;
    }
  }

  corAllocBufferReset(&ka, false);
  free(copy);

  return pollMs;
}



// -----------------------------------------------------------------------------
//
// refused - say on the channel why it is not carried (ABI 12)
//
static void refused(const char* bridgeName, const char* endpoint, const char* why)
{
#if BRIDGE_ABI_VERSION >= 12
  if ((hostP != NULL) && (hostP->abiVersion >= 12) && (hostP->channelStatusIn != NULL))
    hostP->channelStatusIn(bridgeName, endpoint, BridgeChannelDormant, why);
#endif

  if (strcmp(bridgeName, "aas") == 0)
    COR_W("aas: '%s' refused - %s", endpoint, why);
  else
    COR_W("aas '%s': '%s' refused - %s", bridgeName, endpoint, why);
}



// -----------------------------------------------------------------------------
//
// linkChannelAdd - an AssetChannel of a Bridge: a shell's or a submodel's id. linkP NULL: the plugin's own Bridge,
// which has no server
//
static int linkChannelAdd(AasLink* linkP, const char* bridgeName, const char* endpoint, BridgeChannelKind kind, BridgeDirection direction, const char* info)
{
  const char* why = NULL;

  if (kind != BridgeChannelTopic)
  {
    refused(bridgeName, endpoint, "the aas bridge carries a model's values - no service or action channel");
    return BRIDGE_UNSUPPORTED;
  }

  if (linkP == NULL)
  {
    refused(bridgeName, endpoint, "this Bridge has no server - set aas.server.url in the bridge configuration");
    return BRIDGE_BAD_INPUT;
  }

  int64_t pollMs = pollOf(info, &why);

  if (pollMs < 0)
  {
    refused(bridgeName, endpoint, why);
    return BRIDGE_BAD_INPUT;
  }

  int r = (pollMs > 0) ? aasEndpointAdd(linkP->connP, endpoint, direction, pollMs) : BRIDGE_ERR;

  if (r != BRIDGE_OK)
    refused(bridgeName, endpoint, (r == BRIDGE_ERR) ? "out of memory" : "the channel has no endpoint - a shell's id, or a submodel's");

  return r;
}



// -----------------------------------------------------------------------------
//
// The plugin's own Bridge's slots - the file's. A broker of ABI 15 says which channel type an endpoint is
// (channelTypedAdd); an older one hands every channel over alike (channelAddInfo), and each is taken as an
// AssetChannel.
//
static int aasChannelAddInfo(const char* endpoint, BridgeChannelKind kind, BridgeDirection direction, const char* info)
{
  return linkChannelAdd(fileLink, "aas", endpoint, kind, direction, info);
}

#if BRIDGE_ABI_VERSION >= 15
static int aasChannelTypedAdd(const char* endpoint, BridgeChannelType type, BridgeChannelKind kind, BridgeDirection direction, const char* info)
{
  if (type == BridgeChannelTypeAssetChannel)
    return aasChannelAddInfo(endpoint, kind, direction, info);

  refused("aas", endpoint, "the aas bridge carries AssetChannels only - an endpoint is a shell's id, or a submodel's");
  return BRIDGE_UNSUPPORTED;
}
#endif

static int aasChannelAdd(const char* endpoint, BridgeChannelKind kind, BridgeDirection direction)
{
  return aasChannelAddInfo(endpoint, kind, direction, NULL);
}

static int aasChannelDel(const char* endpoint)
{
  return (fileLink != NULL) ? aasEndpointDel(fileLink->connP, endpoint) : BRIDGE_NOT_FOUND;
}

static int aasPublishOut(const char* endpoint, const char* json)
{
  return (fileLink != NULL) ? aasPublish(fileLink->connP, endpoint, json) : BRIDGE_NOT_FOUND;
}

#if BRIDGE_ABI_VERSION >= 13
static int aasPayloadCheckFile(const char* endpoint, const char* attribute, const char* json, char* reasonBuf, int reasonBufLen)
{
  return (fileLink != NULL) ? aasPayloadCheck(fileLink->connP, endpoint, attribute, json, reasonBuf, reasonBufLen) : BRIDGE_OK;
}
#endif

#if BRIDGE_ABI_VERSION >= 14
static int aasInventoryFile(const char* from, int depth, int timeoutMs, char** jsonP, char* errBuf, int errBufLen)
{
  if (fileLink == NULL)
  {
    snprintf(errBuf, errBufLen, "this Bridge has no server");
    return BRIDGE_ERR;
  }

  return aasInventory(fileLink->connP, from, depth, timeoutMs, jsonP, errBuf, errBufLen);
}
#endif



#if BRIDGE_ABI_VERSION >= 11
// -----------------------------------------------------------------------------
//
// aasServiceExecuteOut - an Operation, aas+http[s]://<server>/submodels/<id>/submodel-elements/<idShortPath>: run
// by the Bridge whose server it is on - the same scheme, host and port, the longest base path that is a prefix of
// its path (aasServes). On no Bridge's server: the plugin's own Bridge's invoker (no credentials go to it); without
// one, refused
//
static int aasServiceExecuteOut(const char* url, const char* executionId, const char* inputJson)
{
  if ((strncmp(url, "aas+http://", 11) != 0) && (strncmp(url, "aas+https://", 12) != 0))
    return BRIDGE_NOT_FOUND;

  pthread_rwlock_rdlock(&bridgeLock);

  AasConn* bestP   = NULL;
  int      bestLen = -1;
  int      len     = (fileLink != NULL) ? aasServes(fileLink->connP, &url[4]) : -1;

  if (len > bestLen)
  {
    bestP   = fileLink->connP;
    bestLen = len;
  }

  for (AasBridge* abP = bridgeList; abP != NULL; abP = abP->next)
  {
    if ((len = aasServes(abP->linkP->connP, &url[4])) > bestLen)
    {
      bestP   = abP->linkP->connP;
      bestLen = len;
    }
  }

  if ((bestP == NULL) && (fileLink != NULL))
    bestP = fileLink->connP;

  int r = BRIDGE_NOT_FOUND;

  if (bestP != NULL)
    r = aasServiceExecute(bestP, url, executionId, inputJson);
  else
    COR_W("aas: '%s' - no Bridge of the aas plugin has that server (server.url)", url);

  pthread_rwlock_unlock(&bridgeLock);
  return r;
}
#endif



#if BRIDGE_ABI_VERSION >= 17
// -----------------------------------------------------------------------------
//
// optionsLink - a Bridge's bridgeOptions (bridgeAdd, bridgeUpdate) are the file's "aas" member without its "ngsild":
// { "server", "registry", "push" }. The link made from it; NULL with why, and in *rP whether it is the options
// (BRIDGE_BAD_INPUT) or this plugin that cannot (BRIDGE_ERR)
//
static AasLink* optionsLink(const char* alias, const char* configJson, int* rP, char* errBuf, int errBufLen)
{
  char* text = strdup(configJson);

  *rP = BRIDGE_BAD_INPUT;

  if (text == NULL)
  {
    *rP = BRIDGE_ERR;
    snprintf(errBuf, errBufLen, "out of memory");
    return NULL;
  }

  CorAlloc ka;
  CorJson  cj;
  char     buf[16 * 1024];
  char     tag[160];
  AasLink* lP = NULL;

  corAllocBufferInit(&ka, buf, sizeof(buf), 16 * 1024, NULL, "aas bridgeOptions");
  corJsonCreate(&cj, &ka);

  CorNode* rootP = corJsonParse(&cj, text);
  CorNode* badP  = NULL;

  for (CorNode* nodeP = ((rootP != NULL) && (rootP->type == CorObject)) ? rootP->value.head : NULL; nodeP != NULL; nodeP = nodeP->next)
  {
    if ((strcmp(nodeP->name, "server") != 0) && (strcmp(nodeP->name, "registry") != 0) && (strcmp(nodeP->name, "push") != 0))
    {
      badP = nodeP;
      break;
    }
  }

  snprintf(tag, sizeof(tag), "aas '%.100s'", alias);

  if ((rootP == NULL) || (rootP->type != CorObject))
    snprintf(errBuf, errBufLen, "bridgeOptions - { \"server\": { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" } }");
  else if (badP != NULL)
    snprintf(errBuf, errBufLen, "bridgeOptions.%.100s - the aas bridge takes server, registry and push", badP->name);
  else if ((lP = linkOpen(alias, tag, rootP, errBuf, errBufLen)) == NULL)
  {
    if ((strcmp(errBuf, NO_MEMORY) == 0) || (strcmp(errBuf, NO_START) == 0))
      *rP = BRIDGE_ERR;
    else
    {
      char why[600];

      snprintf(why, sizeof(why), "%s", errBuf);
      snprintf(errBuf, errBufLen, "bridgeOptions.%s", why);
    }
  }

  corAllocBufferReset(&ka, false);
  free(text);
  return lP;
}



// -----------------------------------------------------------------------------
//
// serverTaken - the Bridge that has lP's server.url already, but selfP; NULL: none. bridgeLock held
//
static const char* serverTaken(AasLink* lP, AasBridge* selfP)
{
  if ((fileLink != NULL) && (aasSameServer(fileLink->connP, lP->connP) == true))
    return "aas";

  for (AasBridge* abP = bridgeList; abP != NULL; abP = abP->next)
  {
    if ((abP != selfP) && (aasSameServer(abP->linkP->connP, lP->connP) == true))
      return abP->alias;
  }

  return NULL;
}



// -----------------------------------------------------------------------------
//
// aasBridgeAdd - a Bridge made over the broker's API: its own link, to the server of its bridgeOptions. One Bridge
// per server.url: an Operation is routed by it
//
static int aasBridgeAdd(const char* alias, const char* configJson, void** instancePP, char* errBuf, int errBufLen)
{
  AasBridge* abP = (AasBridge*) calloc(1, sizeof(AasBridge));
  int        r;

  if ((abP == NULL) || ((abP->alias = strdup(alias)) == NULL))
  {
    free(abP);
    snprintf(errBuf, errBufLen, "out of memory");
    return BRIDGE_ERR;
  }

  if ((abP->linkP = optionsLink(alias, configJson, &r, errBuf, errBufLen)) == NULL)
  {
    free(abP->alias);
    free(abP);
    return r;
  }

  pthread_rwlock_wrlock(&bridgeLock);

  const char* otherP = serverTaken(abP->linkP, NULL);

  if (otherP != NULL)
    snprintf(errBuf, errBufLen, "bridgeOptions.server.url - the Bridge '%s' has that server already (one Bridge per server: an Operation goes to the Bridge of its server)", otherP);
  else
  {
    abP->next  = bridgeList;
    bridgeList = abP;
  }

  pthread_rwlock_unlock(&bridgeLock);

  if (otherP != NULL)
  {
    linkClose(abP->linkP, NULL);
    free(abP->alias);
    free(abP);
    return BRIDGE_BAD_INPUT;
  }

  *instancePP = abP;
  return BRIDGE_OK;
}



// -----------------------------------------------------------------------------
//
// aasBridgeUpdate - a new link from the new bridgeOptions, made first: options that cannot be used leave the Bridge
// as it was. Then swapped in, and the old one closed - with its AssetChannels: the broker hands them over again
//
static int aasBridgeUpdate(void* instanceP, const char* configJson, char* errBuf, int errBufLen)
{
  AasBridge* abP   = (AasBridge*) instanceP;
  int        r;
  AasLink*   linkP = optionsLink(abP->alias, configJson, &r, errBuf, errBufLen);

  if (linkP == NULL)
    return r;

  pthread_rwlock_wrlock(&bridgeLock);

  const char* otherP = serverTaken(linkP, abP);
  AasLink*    oldP   = linkP;

  if (otherP != NULL)
    snprintf(errBuf, errBufLen, "bridgeOptions.server.url - the Bridge '%s' has that server already (one Bridge per server: an Operation goes to the Bridge of its server)", otherP);
  else
  {
    oldP       = abP->linkP;
    abP->linkP = linkP;
  }

  pthread_rwlock_unlock(&bridgeLock);

  linkClose(oldP, "the Bridge's bridgeOptions were changed before the invocation ran");   // the old link - or the new one, refused (nothing queued)
  return (otherP != NULL) ? BRIDGE_BAD_INPUT : BRIDGE_OK;
}



// -----------------------------------------------------------------------------
//
// aasBridgeDel - the Bridge's link closed and the Bridge gone
//
static void aasBridgeDel(void* instanceP)
{
  AasBridge* abP = (AasBridge*) instanceP;

  pthread_rwlock_wrlock(&bridgeLock);
  for (AasBridge** prevPP = &bridgeList; *prevPP != NULL; prevPP = &(*prevPP)->next)
  {
    if (*prevPP == abP)
    {
      *prevPP = abP->next;
      break;
    }
  }
  pthread_rwlock_unlock(&bridgeLock);

  linkClose(abP->linkP, "the Bridge was deleted before the invocation ran");
  free(abP->alias);
  free(abP);
}



// -----------------------------------------------------------------------------
//
// A Bridge's slots - as the plugin's own Bridge's, on its link
//
static int aasInstChannelAdd(void* instanceP, const char* endpoint, BridgeChannelType type, BridgeChannelKind kind, BridgeDirection direction, const char* info)
{
  AasBridge* abP = (AasBridge*) instanceP;

  if (type != BridgeChannelTypeAssetChannel)
  {
    refused(abP->alias, endpoint, "the aas bridge carries AssetChannels only - an endpoint is a shell's id, or a submodel's");
    return BRIDGE_UNSUPPORTED;
  }

  return linkChannelAdd(abP->linkP, abP->alias, endpoint, kind, direction, info);
}

static int aasInstChannelDel(void* instanceP, const char* endpoint)
{
  return aasEndpointDel(((AasBridge*) instanceP)->linkP->connP, endpoint);
}

static int aasInstPublish(void* instanceP, const char* endpoint, const char* json)
{
  return aasPublish(((AasBridge*) instanceP)->linkP->connP, endpoint, json);
}

static int aasInstPayloadCheck(void* instanceP, const char* endpoint, const char* attribute, const char* json, char* reasonBuf, int reasonBufLen)
{
  return aasPayloadCheck(((AasBridge*) instanceP)->linkP->connP, endpoint, attribute, json, reasonBuf, reasonBufLen);
}

static int aasInstInventory(void* instanceP, const char* from, int depth, int timeoutMs, char** jsonP, char* errBuf, int errBufLen)
{
  return aasInventory(((AasBridge*) instanceP)->linkP->connP, from, depth, timeoutMs, jsonP, errBuf, errBufLen);
}
#endif



#if BRIDGE_ABI_VERSION >= 11
// -----------------------------------------------------------------------------
//
// aasServiceCancel - an invocation the server is running is not taken back
//
static int aasServiceCancel(const char* url, const char* executionId)
{
  (void) url;
  (void) executionId;

  return BRIDGE_UNSUPPORTED;
}
#endif



// -----------------------------------------------------------------------------
//
// aasVersionInfo - one line for GET /version: the plugin, and what it links
//
static const char* aasVersionInfo(void)
{
  static char info[128];

  snprintf(info, sizeof(info), "aas 0.1.0 (%s)", aasHttpVersion());
  return info;
}



// -----------------------------------------------------------------------------
//
// bridgeRegister - the one symbol the broker looks for, and the one this .so exports
//
// A slot is filled only when the broker's abiVersion has it; abiVersion is then overwritten with this
// plugin's.
//
__attribute__((visibility("default"))) void bridgeRegister(BridgeDriver* driverP)
{
  if (driverP->abiVersion < 1)
    driverP->abiVersion = 1;                          // a host from before the handshake

  driverP->alias       = "aas";                       // --bridges aas, and its member of --bridgeConfig
  driverP->version     = "0.1.0";
  driverP->args        = NULL;
  driverP->init        = aasInit;
  driverP->close       = aasClose;
  driverP->versionInfo = aasVersionInfo;
  driverP->channelAdd  = aasChannelAdd;
  driverP->channelDel  = aasChannelDel;
  driverP->publish     = aasPublishOut;

  if (driverP->abiVersion >= 9)
    driverP->channelAddInfo = aasChannelAddInfo;

#if BRIDGE_ABI_VERSION >= 11
  if (driverP->abiVersion >= 11)
  {
    driverP->serviceSchemes = "aas+http,aas+https";   // aas+http[s]://<server>/submodels/<id>/submodel-elements/<path> - an Operation
    driverP->serviceExecute = aasServiceExecuteOut;
    driverP->serviceCancel  = aasServiceCancel;
  }
#endif

#if BRIDGE_ABI_VERSION >= 13
  if (driverP->abiVersion >= 13)
    driverP->payloadCheck = aasPayloadCheckFile;         // a value that does not fit the element's valueType: 400
#endif

#if BRIDGE_ABI_VERSION >= 14
  if (driverP->abiVersion >= 14)
    driverP->inventory = aasInventoryFile;                // for a mapping tool: the server's shells and submodels
#endif

#if BRIDGE_ABI_VERSION >= 15
  if (driverP->abiVersion >= 15)
    driverP->channelTypedAdd = aasChannelTypedAdd;
#endif

#if BRIDGE_ABI_VERSION >= 17
  //
  // ABI 17 - more Bridges than the file's: one link each, to the server of their bridgeOptions
  //
  if (driverP->abiVersion >= 17)
  {
    driverP->bridgeAdd        = aasBridgeAdd;
    driverP->bridgeUpdate     = aasBridgeUpdate;
    driverP->bridgeDel        = aasBridgeDel;
    driverP->instChannelAdd   = aasInstChannelAdd;
    driverP->instChannelDel   = aasInstChannelDel;
    driverP->instPublish      = aasInstPublish;
    driverP->instPayloadCheck = aasInstPayloadCheck;
    driverP->instInventory    = aasInstInventory;
  }
#endif

  driverP->abiVersion  = BRIDGE_ABI_VERSION;
}
