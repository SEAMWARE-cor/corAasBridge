//
// FILE            aasRegisterTest.c
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// The seam: the plugin registered, configured, given AssetChannels and Bridges, and stopped as the broker does it
//
#include <pthread.h>                                  // pthread_*
#include <stdio.h>                                    // snprintf
#include <stdlib.h>                                   // setenv, free
#include <string.h>                                   // strncmp

#include "mocks.h"                                    // *Mock
#include "aasTest.h"                                  // driver, driverStart, assetAdd, server*

extern void bridgeRegister(BridgeDriver* driverP);

#define SUBMODEL "{\"id\":\"M\",\"submodelElements\":[{\"modelType\":\"Property\",\"idShort\":\"P\",\"valueType\":\"xs:int\",\"value\":\"1\"}]}"



COR_TEST(registerFillsWhatTheBrokerHas)
{
  static const int abis[] = { 0, 9, 11, 13, 14, 15, 17 };

  for (int ix = 0; ix < 7; ix++)
  {
    BridgeDriver d = { .abiVersion = abis[ix] };

    bridgeRegister(&d);
    COR_CHECK_STR(d.alias, "aas");
    COR_CHECK_INT(d.abiVersion, BRIDGE_ABI_VERSION);
    COR_CHECK(d.channelAdd != NULL);
    COR_CHECK_INT(d.channelAddInfo  != NULL, abis[ix] >= 9);
    COR_CHECK_INT(d.serviceExecute  != NULL, abis[ix] >= 11);
    COR_CHECK_INT(d.payloadCheck    != NULL, abis[ix] >= 13);
    COR_CHECK_INT(d.inventory       != NULL, abis[ix] >= 14);
    COR_CHECK_INT(d.channelTypedAdd != NULL, abis[ix] >= 15);
    COR_CHECK_INT(d.bridgeAdd       != NULL, abis[ix] >= 17);
    COR_CHECK(strncmp(d.versionInfo(), "aas 0.1.0 (OpenSSL ", 19) == 0);
  }
}



//
// refused - an AssetChannel with this channelInfo: refused, with this reason
//
static void refused(const char* info, const char* reason)
{
  char said[256];

  testBrokerForget();
  COR_CHECK_INT(assetAdd("M", BridgeDirectionIn, info), BRIDGE_BAD_INPUT);
  snprintf(said, sizeof(said), "channelStatusIn aas M 1 %s\n", reason);
  COR_CHECK_STR(testBrokerSaid(), said);
}

#define POLL(value) "[{\"key\":\"pollInterval\",\"value\":\"" value "\"}]"

COR_TEST(theFilesBridge)
{
  static const char* bad[] = { POLL("5S"), POLL("P5S"), POLL("PT"), POLL("PT5"), POLL("PTS"), POLL("PT-5S"), POLL("PT5M5H"), POLL("PT5S5S"), POLL("PT5X"), POLL("PT0.09S"),
                               POLL("PTinfS"), POLL("PTnanS"), POLL("PT1e300S"), POLL("PT8785H"), "[{\"key\":\"pollInterval\"}]" };
  char*              inventory;
  char               why[256];

  serverStart(false);
  COR_CHECK_INT(driverStart(SERVER), BRIDGE_OK);

  for (int ix = 0; ix < (int) (sizeof(bad) / sizeof(bad[0])); ix++)
    refused(bad[ix], "channelInfo pollInterval is an ISO 8601 duration of at least 0.1 s and at most a year - PT5S, PT0.5S, PT1M");
  refused("[{\"key\":\"qos\",\"value\":\"1\"}]", "the aas bridge takes one channelInfo key: pollInterval");
  refused("[7]", "the aas bridge takes one channelInfo key: pollInterval");

  testBrokerForget();
  COR_CHECK_INT(driver.channelTypedAdd("t", BridgeChannelTypeChannel, BridgeChannelTopic, BridgeDirectionIn, NULL), BRIDGE_UNSUPPORTED);
  COR_CHECK_INT(driver.channelAdd("s", BridgeChannelService, BridgeDirectionIn), BRIDGE_UNSUPPORTED);
  COR_CHECK_INT(assetAdd("", BridgeDirectionIn, NULL), BRIDGE_BAD_INPUT);
  strdupMock = noCopy;                                // channelInfo, and the endpoint
  noCopyOf   = "pollInterval";
  COR_CHECK_INT(assetAdd("i", BridgeDirectionIn, FAST), BRIDGE_ERR);
  noCopyOf   = "e";
  COR_CHECK_INT(assetAdd("e", BridgeDirectionIn, NULL), BRIDGE_ERR);
  strdupMock = NULL;
  COR_CHECK_STR(testBrokerSaid(), "channelStatusIn aas t 1 the aas bridge carries AssetChannels only - an endpoint is a shell's id, or a submodel's\n"
                                  "channelStatusIn aas s 1 the aas bridge carries a model's values - no service or action channel\n"
                                  "channelStatusIn aas  1 the channel has no endpoint - a shell's id, or a submodel's\n"
                                  "channelStatusIn aas i 1 out of memory\n"
                                  "channelStatusIn aas e 1 out of memory\n");

  serverAnswers("GET /submodels/TQ", 200, SUBMODEL);
  serverAnswers("PATCH /submodels/TQ/submodel-elements/P/$value", 204, "");
  COR_CHECK_INT(assetAdd("M", BridgeDirectionBoth, POLL("PT1H30M0.5S")), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("sampleIn aas M {\"model\":", 2000));
  COR_CHECK_INT(driver.payloadCheck("M#P", "P", "\"a\"", why, sizeof(why)), BRIDGE_BAD_INPUT);
  COR_CHECK_INT(driver.publish("M#P", "2"), BRIDGE_OK);
  COR_CHECK(serverAwait("PATCH /submodels/TQ/submodel-elements/P/$value 2\n", 1, 2000));
  COR_CHECK_INT(driver.inventory("M", 0, 1000, &inventory, why, sizeof(why)), BRIDGE_OK);
  free(inventory);
  COR_CHECK_INT(driver.channelDel("M"), BRIDGE_OK);
  COR_CHECK_INT(driver.channelDel("M"), BRIDGE_NOT_FOUND);
  COR_CHECK_INT(driver.serviceCancel("aas+http://x", "e"), BRIDGE_UNSUPPORTED);
  driver.close();
  serverEnd();
}



COR_TEST(noFilesBridge)
{
  char* inventory;
  char  why[256];

  COR_CHECK_INT(driverStart("{ \"aas\": { \"ngsild\": {} } }"), BRIDGE_OK);
  COR_CHECK_INT(assetAdd("M", BridgeDirectionIn, NULL), BRIDGE_BAD_INPUT);
  COR_CHECK_STR(testBrokerSaid(), "channelStatusIn aas M 1 this Bridge has no server - set aas.server.url in the bridge configuration\n");
  COR_CHECK_INT(driver.channelDel("M"), BRIDGE_NOT_FOUND);
  COR_CHECK_INT(driver.publish("M#P", "1"), BRIDGE_NOT_FOUND);
  COR_CHECK_INT(driver.payloadCheck("M#P", "P", "1", why, sizeof(why)), BRIDGE_OK);
  COR_CHECK_INT(driver.inventory(NULL, 0, 1000, &inventory, why, sizeof(why)), BRIDGE_ERR);
  COR_CHECK_STR(why, "this Bridge has no server");
  COR_CHECK_INT(driver.serviceExecute("aas+http://x/submodels/TQ/submodel-elements/O", "e", "{}"), BRIDGE_NOT_FOUND);
  COR_CHECK_INT(driver.serviceExecute("http://x", "e", "{}"), BRIDGE_NOT_FOUND);
  driver.close();
}



static size_t halfRead(void* buf, size_t size, size_t n, FILE* fP)
{
  (void) buf;
  (void) size;
  (void) fP;
  return n / 2;
}

COR_TEST(aConfigurationThatCannotBeUsed)
{
  COR_CHECK_INT(driverStart("{ \"aas\": { \"registry\": {} } }"), BRIDGE_BAD_INPUT);
  COR_CHECK_INT(driverStart("{ \"aas\": { \"push\": {} } }"), BRIDGE_BAD_INPUT);
  COR_CHECK_INT(driverStart("{ \"aas\": { \"server\": {} } }"), BRIDGE_BAD_INPUT);
  COR_CHECK_INT(driver.init("/no/such/file", &testBroker), BRIDGE_ERR);
  freadMock = halfRead;
  COR_CHECK_INT(driverStart(SERVER), BRIDGE_ERR);     // not a plugin without a server, in silence
  freadMock = NULL;
  COR_CHECK_INT(driver.init(NULL, &testBroker), BRIDGE_OK);
  driver.close();
}



// -----------------------------------------------------------------------------
//
// Bridges over the broker's API
//
static char why[600];

static void* bridgeAdd(const char* alias, const char* options)
{
  void* instanceP = NULL;

  why[0] = 0;
  int r  = driver.bridgeAdd(alias, options, &instanceP, why, sizeof(why));
  COR_CHECK_INT(r, (why[0] == 0) ? BRIDGE_OK : BRIDGE_BAD_INPUT);
  return instanceP;
}

#define URL      "\"url\":\"http://x\""
#define HTTPS    "\"url\":\"https://x\""
#define OPT(server, more) "{\"server\":{" server "}" more "}"
#define OAUTH(tokenUrl, env) ",\"oauth2\":{\"tokenUrl\":\"" tokenUrl "\",\"clientId\":\"c\",\"clientSecretEnv\":\"" env "\"}"

COR_TEST(bridgeOptionsAreChecked)
{
  static const struct { const char* options; const char* why; } v[] =
  {
    { "no JSON",                                         "bridgeOptions - { \"server\": { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" } }" },
    { "[]",                                              "bridgeOptions - { \"server\": { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" } }" },
    { "{\"servers\":{}}",                                "bridgeOptions.servers - the aas bridge takes server, registry and push" },
    { "{}",                                              "bridgeOptions.server - { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" }, where the AAS API is" },
    { "{\"server\":7}",                                  "bridgeOptions.server - { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" }, where the AAS API is" },
    { OPT("", ""),                                       "bridgeOptions.server.url - http[s]://<host>[:<port>][/<base path>], where the AAS API is" },
    { OPT(URL ",\"authorizationEnv\":\"AAS_T_NONE\"", ""), "bridgeOptions.server.authorizationEnv names an environment variable that is not set" },
    { OPT(URL ",\"authorizationEnv\":\"AAS_T\",\"oauth2\":{}", ""), "bridgeOptions.server.authorizationEnv and server.oauth2 - one of them" },
    { OPT(URL ",\"clientKey\":\"k\"", ""),               "bridgeOptions.server.clientKey without server.clientCert" },
    { OPT(URL ",\"clientCert\":\"k\"", ""),              "bridgeOptions.server.clientCert - the url is not https" },
    { OPT(HTTPS ",\"caFile\":\"/no/such/file\"", ""),    "bridgeOptions.server.caFile is no PEM file of CA certificates" },
    { OPT(URL ",\"oauth2\":7", ""),                      "bridgeOptions.server.oauth2 - { \"tokenUrl\", \"clientId\", \"clientSecretEnv\", \"scope\" }" },
    { OPT(URL ",\"oauth2\":{}", ""),                     "bridgeOptions.server.oauth2 needs tokenUrl, clientId and clientSecretEnv" },
    { OPT(URL OAUTH("http://y", "AAS_T_NONE"), ""),      "bridgeOptions.server.oauth2.clientSecretEnv names an environment variable that is not set" },
    { OPT(URL OAUTH("y", "AAS_T"), ""),                  "bridgeOptions.server.oauth2.tokenUrl is http[s]://<host>[:<port>]/<path>" },
    { OPT(URL, ",\"registry\":{}"),                      "bridgeOptions.registry - { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" }, where the AAS registry is" },
    { OPT(URL, ",\"registry\":7"),                       "bridgeOptions.registry - { \"url\": \"http[s]://<host>[:<port>][/<base path>]\" }, where the AAS registry is" },
    { OPT(URL, ",\"registry\":{\"url\":\"y\"}"),         "bridgeOptions.registry.url - y: url is http[s]://<host>[:<port>][/<base path>]" },
    { OPT(URL, ",\"push\":{}"),                          "bridgeOptions.push - { \"url\": \"mqtt[s]://<host>[:<port>]\" }, the MQTT broker the AAS server publishes its events to" },
    { OPT(URL, ",\"push\":{\"url\":\"mqtt://y\",\"usernameEnv\":\"AAS_T_NONE\"}"), "bridgeOptions.push.usernameEnv names an environment variable that is not set" },
    { OPT(URL, ",\"push\":{\"url\":\"mqtt://y\",\"usernameEnv\":\"AAS_T\",\"passwordEnv\":\"AAS_T_NONE\"}"), "bridgeOptions.push.passwordEnv names an environment variable that is not set" },
    { OPT(URL, ",\"push\":{\"url\":\"y\"}"),             "bridgeOptions.push.url - mqtt[s]://<host>[:<port>], the MQTT broker the AAS server publishes its events to" }
  };

  setenv("AAS_T", "x", 1);
  COR_CHECK_INT(driverStart("{}"), BRIDGE_OK);
  for (int ix = 0; ix < (int) (sizeof(v) / sizeof(v[0])); ix++)
  {
    COR_CHECK(bridgeAdd("b", v[ix].options) == NULL);
    COR_CHECK_STR(why, v[ix].why);
  }
  driver.close();
}



static int callocsLeft;

static void* noMoreCallocs(size_t n, size_t size)
{
  return (callocsLeft-- > 0) ? __real_calloc(n, size) : NULL;
}

static int noThread(pthread_t* tidP, const pthread_attr_t* attrP, void* (*func)(void*), void* arg)
{
  (void) tidP;
  (void) attrP;
  (void) func;
  (void) arg;
  return 11;
}

COR_TEST(noMemoryForABridge)
{
  void* instanceP;

  COR_CHECK_INT(driverStart("{}"), BRIDGE_OK);

  callocMock = noMoreCallocs;                         // the Bridge, its link, its targets
  for (int ix = 0; ix < 3; ix++)
  {
    callocsLeft = ix;
    COR_CHECK(driver.bridgeAdd("b", OPT(URL, ""), &instanceP, why, sizeof(why)) == BRIDGE_ERR);
    COR_CHECK_STR(why, "out of memory");
  }
  callocMock = NULL;

  strdupMock = noCopy;                                // the options, a caFile
  noCopyOf   = "server";
  COR_CHECK(driver.bridgeAdd("b", OPT(URL, ""), &instanceP, why, sizeof(why)) == BRIDGE_ERR);
  COR_CHECK_STR(why, "out of memory");
  noCopyOf   = "/ca";
  COR_CHECK(driver.bridgeAdd("b", OPT(URL ",\"caFile\":\"/c\\u0061\"", ""), &instanceP, why, sizeof(why)) == BRIDGE_ERR);
  COR_CHECK_STR(why, "out of memory");
  strdupMock = NULL;

  pthread_createMock = noThread;
  COR_CHECK(driver.bridgeAdd("b", OPT(URL, ""), &instanceP, why, sizeof(why)) == BRIDGE_ERR);
  COR_CHECK_STR(why, "the plugin's threads could not be started, or out of memory");
  driver.close();
}



static char options[4][500];

static const char* optionsAt(int ix, const char* basePath, const char* more)
{
  snprintf(options[ix], sizeof(options[ix]), "{\"server\":{\"url\":\"%s%s\"}%s}", serverUrl, basePath, more);
  return options[ix];
}

//
// The credentials of a server's OAuth2 client and of its push, and its registry: a Bridge with all there is, and one server
// for each Bridge
//
COR_TEST(moreBridges)
{
  char  taken[300];
  char  reason[256];
  char* inventory;

  setenv("AAS_T", "x", 1);
  serverStart(false);
  COR_CHECK_INT(driverStart(SERVER), BRIDGE_OK);
  serverAnswers("GET /b/submodels/TQ", 200, SUBMODEL);
  serverAnswers("PATCH /b/submodels/TQ/submodel-elements/P/$value", 204, "");

  void* bP = bridgeAdd("plant b", optionsAt(0, "/b", ""));
  COR_CHECK(bP != NULL);
  COR_CHECK(bridgeAdd("c", optionsAt(1, "", "")) == NULL);
  COR_CHECK_STR(why, "bridgeOptions.server.url - the Bridge 'aas' has that server already (one Bridge per server: an Operation goes to the Bridge of its server)");
  COR_CHECK(bridgeAdd("c", optionsAt(1, "/b/", "")) == NULL);
  COR_CHECK_STR(why, "bridgeOptions.server.url - the Bridge 'plant b' has that server already (one Bridge per server: an Operation goes to the Bridge of its server)");

  COR_CHECK_INT(driver.instChannelAdd(bP, "t", BridgeChannelTypeDataChannel, BridgeChannelTopic, BridgeDirectionIn, NULL), BRIDGE_UNSUPPORTED);
  COR_CHECK_STR(testBrokerSaid(), "channelStatusIn plant b t 1 the aas bridge carries AssetChannels only - an endpoint is a shell's id, or a submodel's\n");
  COR_CHECK_INT(driver.instChannelAdd(bP, "M", BridgeChannelTypeAssetChannel, BridgeChannelTopic, BridgeDirectionBoth, FAST), BRIDGE_OK);
  COR_CHECK(testBrokerAwait("sampleIn plant b M {\"model\":", 2000));
  COR_CHECK_INT(driver.instPayloadCheck(bP, "M#P", "P", "\"a\"", reason, sizeof(reason)), BRIDGE_BAD_INPUT);
  COR_CHECK_INT(driver.instPublish(bP, "M#P", "2"), BRIDGE_OK);
  COR_CHECK(serverAwait("PATCH /b/submodels/TQ/submodel-elements/P/$value 2\n", 1, 2000));
  COR_CHECK_INT(driver.instInventory(bP, "M", 0, 1000, &inventory, reason, sizeof(reason)), BRIDGE_OK);
  free(inventory);
  COR_CHECK_INT(driver.instChannelDel(bP, "M"), BRIDGE_OK);

  //
  // Options that cannot be used, or another's server: the Bridge as it was
  //
  COR_CHECK_INT(driver.bridgeUpdate(bP, "{}", why, sizeof(why)), BRIDGE_BAD_INPUT);
  COR_CHECK_INT(driver.bridgeUpdate(bP, optionsAt(1, "", ""), why, sizeof(why)), BRIDGE_BAD_INPUT);
  COR_CHECK(strstr(why, "the Bridge 'aas' has that server already") != NULL);
  COR_CHECK_INT(driver.instChannelAdd(bP, "M", BridgeChannelTypeAssetChannel, BridgeChannelTopic, BridgeDirectionBoth, FAST), BRIDGE_OK);
  testBrokerForget();
  COR_CHECK(testBrokerAwait("sampleIn plant b M {\"model\":", 2000));

  snprintf(taken, sizeof(taken), ",\"registry\":{\"url\":\"%s/r\"},\"push\":{\"url\":\"mqtt://127.0.0.1:1\",\"usernameEnv\":\"AAS_T\",\"passwordEnv\":\"AAS_T\"}", serverUrl);
  COR_CHECK_INT(driver.bridgeUpdate(bP, optionsAt(2, "/b", taken), why, sizeof(why)), BRIDGE_OK);     // its own server is not another's
  COR_CHECK_INT(driver.instChannelDel(bP, "M"), BRIDGE_NOT_FOUND);                                    // the broker hands them over again
  COR_CHECK_INT(driver.instChannelAdd(bP, "M", BridgeChannelTypeAssetChannel, BridgeChannelTopic, BridgeDirectionBoth, FAST), BRIDGE_OK);
  COR_CHECK(serverAwait("GET /r/shell-descriptors/TQ\n", 1, 2000));

  void* cP = bridgeAdd("c", optionsAt(3, "/c", ""));
  driver.bridgeDel(bP);                               // not the list's first
  COR_CHECK(cP != NULL);
  COR_CHECK(bridgeAdd("d", optionsAt(0, "/b", "")) != NULL);
  driver.close();                                     // with what is left
  serverEnd();
}



//
// An Operation goes to the Bridge its server is, the longest base path that fits; on nobody's server, to the file's
//
static void executed(const char* url, const char* said)
{
  char full[200];

  snprintf(full, sizeof(full), "aas+%s%s/submodels/TQ/submodel-elements/O", (url[0] == 'h') ? "" : serverUrl, url);
  testBrokerForget();
  COR_CHECK_INT(driver.serviceExecute(full, "e", "{}"), (said == NULL) ? BRIDGE_NOT_FOUND : BRIDGE_OK);
  if (said != NULL)
    COR_CHECK(testBrokerAwait(said, 3000));
}

COR_TEST(whoExecutesAnOperation)
{
  serverStart(false);
  COR_CHECK_INT(driverStart(SERVER), BRIDGE_OK);
  bridgeAdd("b", optionsAt(0, "/b", ""));
  bridgeAdd("bc", optionsAt(1, "/b/c", ""));
  executed("", "serviceUpdateIn aas e failed");
  executed("/b", "serviceUpdateIn b e failed");
  executed("/b/c", "serviceUpdateIn bc e failed");
  executed("/bx", "serviceUpdateIn aas e failed");
  executed("http://127.0.0.1:1", "serviceUpdateIn aas e failed");
  driver.close();

  COR_CHECK_INT(driverStart("{}"), BRIDGE_OK);
  bridgeAdd("b", optionsAt(0, "/b", ""));
  executed("/b", "serviceUpdateIn b e failed");
  executed("/x", NULL);
  driver.close();
  serverEnd();
}
