//
// FILE            aasHttpTest.c
//
// Copyright 2026 Seamware
// SPDX-License-Identifier: Apache-2.0
//
// HTTP to a server: where it is, the request as it goes out, every way a response can come or not come, TLS, and OAuth2
//
#include <arpa/inet.h>                                // htons
#include <errno.h>                                    // errno, EINPROGRESS
#include <netinet/in.h>                               // struct sockaddr_in
#include <stdio.h>                                    // snprintf
#include <string.h>                                   // memset, strcmp, strstr

#include "../../src/aasHttp.h"                        // aasTarget*, aasRequest, aasOauth2*
#include "mocks.h"                                    // *Mock
#include "aasTest.h"                                  // server*

#define OK2 "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"



COR_TEST(whereAServerIs)
{
  static const struct { const char* url; bool tls; const char* host; int port; const char* basePath; } good[] =
  {
    { "http://aas.acme.example",                    false, "aas.acme.example", 80,   "" },
    { "https://aas.acme.example/",                  true,  "aas.acme.example", 443,  "" },
    { "http://127.0.0.1:8081/api/v3.0//",           false, "127.0.0.1",        8081, "/api/v3.0" },
    { "https://aas.acme.example:65535/x",           true,  "aas.acme.example", 65535, "/x" }
  };
  static const struct { const char* url; const char* why; } bad[] =
  {
    { "ftp://x",        "server.url is http[s]://<host>[:<port>][/<base path>]" },
    { "http://",        "server.url has no host" },
    { "http:///x",      "server.url has no host" },
    { "http://x:0",     "server.url has a port that is no TCP port" },
    { "http://x:65536", "server.url has a port that is no TCP port" },
    { "http://x:80a/",  "server.url has a port that is no TCP port" },
    { "http://x:",      "server.url has a port that is no TCP port" }
  };
  AasTarget target;
  char      longUrl[2100];

  for (int ix = 0; ix < (int) (sizeof(good) / sizeof(good[0])); ix++)
  {
    COR_CHECK(aasTargetInit(&target, good[ix].url, "Bearer x", NULL) == NULL);
    COR_CHECK_INT(target.tls, good[ix].tls);
    COR_CHECK_STR(target.host, good[ix].host);
    COR_CHECK_INT(target.port, good[ix].port);
    COR_CHECK_STR(target.basePath, good[ix].basePath);
    COR_CHECK_STR(target.authorization, "Bearer x");
    aasTargetRelease(&target);
  }

  for (int ix = 0; ix < (int) (sizeof(bad) / sizeof(bad[0])); ix++)
    COR_CHECK_STR(aasTargetInit(&target, bad[ix].url, NULL, NULL), bad[ix].why);

  memset(longUrl, 'x', sizeof(longUrl) - 1);
  longUrl[sizeof(longUrl) - 1] = 0;
  memcpy(longUrl, "http://", 7);
  COR_CHECK_STR(aasTargetInit(&target, longUrl, NULL, NULL), "server.url has no host");
  memcpy(longUrl, "http://x/", 9);
  COR_CHECK_STR(aasTargetInit(&target, longUrl, NULL, NULL), "server.url has a base path that is too long");
  COR_CHECK_STR(aasTargetInit(&target, "http://x", longUrl, NULL), "the Authorization header (server.authorizationEnv) is too long, or more than one line");
  COR_CHECK_STR(aasTargetInit(&target, "http://x", "Bearer x\r\nX: y", NULL), "the Authorization header (server.authorizationEnv) is too long, or more than one line");
}



//
// toTheServer - a connect mock: whatever the port, the test's server
//
static int toTheServer(int fd, const struct sockaddr* addrP, socklen_t len)
{
  struct sockaddr_in addr = *(const struct sockaddr_in*) addrP;

  addr.sin_port = htons(serverPort);
  return __real_connect(fd, (struct sockaddr*) &addr, len);
}

COR_TEST(theRequestAsItGoesOut)
{
  AasTarget target;
  char      url[100];
  char      head[400];
  char*     body;

  serverStart(false);
  snprintf(url, sizeof(url), "%s/api", serverUrl);
  COR_CHECK(aasTargetInit(&target, url, "Basic eDp5", NULL) == NULL);

  serverRaw(OK2);
  COR_CHECK_INT(aasRequest(&target, "PATCH", "/x/$value", "300", &body, 2000), 200);
  COR_CHECK_STR(body, "ok");
  free(body);
  snprintf(head, sizeof(head), "PATCH /api/x/$value HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nAuthorization: Basic eDp5\r\nAccept: application/json\r\n"
           "Content-Type: application/json\r\nContent-Length: 3\r\nConnection: close\r\n\r\n", serverPort);
  COR_CHECK_STR(serverHead(), head);
  COR_CHECK_STR(serverAsked(), "PATCH /api/x/$value 300\n");

  connectMock = toTheServer;                          // the scheme's port is not in the Host header
  COR_CHECK(aasTargetInit(&target, "http://127.0.0.1", NULL, NULL) == NULL);
  serverRaw(OK2);
  COR_CHECK_INT(aasRequest(&target, "GET", "/y", NULL, &body, 2000), 200);
  free(body);
  COR_CHECK_STR(serverHead(), "GET /y HTTP/1.1\r\nHost: 127.0.0.1\r\nAccept: application/json\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");

  serverEnd();
}



//
// answered - a response, and what is made of it; status 0: with this error. Only a server that goes silent is waited for
//
static void answered(AasTarget* targetP, const char* raw, int status, const char* bodyOrError)
{
  char* body;
  bool  silent    = (status == 0) && (raw[0] != 0) && (raw[strlen(raw) - 1] == HOLD[0]);
  int   timeoutMs = (silent == false) ? 20000 : (targetP->tls == true) ? 2000 : 200;

  serverRaw(raw);
  COR_CHECK_INT(aasRequest(targetP, "GET", "/", NULL, &body, timeoutMs), status);

  if (status != 0)
    COR_CHECK_STR(body, bodyOrError);
  else
  {
    COR_CHECK(body == NULL);
    COR_CHECK_STR(aasHttpError(), bodyOrError);
  }

  free(body);
}

COR_TEST(everyKindOfResponse)
{
  AasTarget   target;
  static char longLine[20 * 1024];
  static char big[100 * 1024];

  serverStart(false);
  COR_CHECK(aasTargetInit(&target, serverUrl, NULL, NULL) == NULL);

  answered(&target, "HTTP/1.1 200 OK\r\ncontent-length: 4\r\nX: y\r\n\r\n1234", 200, "1234");
  answered(&target, "HTTP/1.1 200 OK\nContent-Length: 1\n\n1", 200, "1");                                    // a bare LF
  answered(&target, "HTTP/1.0 200 OK\r\n\r\nuntil it closes", 200, "until it closes");
  answered(&target, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n" HOLD, 200, NULL);
  answered(&target, "HTTP/1.1 204 No Content\r\n\r\n" HOLD, 204, NULL);                                     // no body, and no wait for one
  answered(&target, "HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\n3;x=y\r\nabc\r\nA\r\n0123456789\r\n0\r\n\r\n" HOLD, 200, "abc0123456789");
  answered(&target, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: x\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n1", 200, "1");

  memcpy(big, "HTTP/1.1 200 OK\r\n\r\n", 19);                                                              // more than the reader's buffer
  memset(&big[19], 'b', sizeof(big) - 20);
  answered(&target, big, 200, &big[19]);

  //
  // Not all of it: 12 of 1234 is another value
  //
  answered(&target, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n12", 0, "the response ended before its end");
  answered(&target, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n12" HOLD, 0, "the response ended before its end");
  answered(&target, "HTTP/1.1 200 OK\r\n\r\n12" HOLD, 0, "the response ended before its end");
  answered(&target, "HTTP/1.1 200 OK\r\nContent-Le", 0, "the response ended before its end");
  answered(&target, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\n12", 0, "the response ended before its end");
  answered(&target, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n12\r\n", 0, "the response ended before its end");
  answered(&target, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n1234\r\n0\r\n\r\n", 0, "the response ended before its end");
  answered(&target, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n-2\r\n12\r\n", 0, "the response ended before its end");

  answered(&target, "", 0, "no HTTP response");
  answered(&target, HOLD, 0, "no HTTP response");
  answered(&target, "SSH-2.0-OpenSSH_9.9\r\n", 0, "no HTTP response");
  answered(&target, "HTTP/1.1 0 X\r\n\r\n", 0, "no HTTP response");

  memset(longLine, 'h', sizeof(longLine) - 1);                                                             // longer than the reader's buffer, and than a line's
  answered(&target, longLine, 0, "no HTTP response");
  longLine[5000] = '\n';
  longLine[5001] = 0;
  answered(&target, longLine, 0, "no HTTP response");

  serverEnd();
}



//
// A server whose answer has no end: it is not read to the end of time
//
COR_TEST(anAnswerWithNoEnd)
{
  static char endless[2][17 * 1024 * 1024 + 200];
  static char heads[100 * 1024] = "HTTP/1.1 200 OK\r\n";
  static char interims[100 * 1024];
  const char* start[2] = { "HTTP/1.1 200 OK\r\n\r\n", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n7FFFFFFF\r\n" };
  AasTarget   target;

  serverStart(false);
  COR_CHECK(aasTargetInit(&target, serverUrl, NULL, NULL) == NULL);

  for (int ix = 0; ix < 2; ix++)
  {
    memset(endless[ix], 'e', 17 * 1024 * 1024);
    memcpy(endless[ix], start[ix], strlen(start[ix]));
    strcpy(&endless[ix][17 * 1024 * 1024], HOLD);
    answered(&target, endless[ix], 0, "the response is larger than 16 MiB");
  }

  for (int ix = 0; ix < 1100; ix++)
  {
    strcpy(&heads[17 + ix * 6], "X: y\r\n");
    strcpy(&interims[ix * 25], "HTTP/1.1 100 Continue\r\n\r\n");
  }
  strcat(heads, HOLD);
  strcat(interims, HOLD);
  answered(&target, heads, 0, "the response has more than 1000 header lines");
  answered(&target, interims, 0, "the response has more than 1000 header lines");

  serverEnd();
}



//
// A URL of somebody else's - an Operation's endpoint, a registry's href - is one URL, not more headers
//
COR_TEST(aUrlWithALineBreakInIt)
{
  static const char* bad[] = { "http://x/a\r\nX: y", "http://x\r\nX: y/", "http://x/a b", "http://x/a\tb", "http://x/a\x7f" };
  AasTarget          target;
  char*              body;

  for (int ix = 0; ix < 5; ix++)
    COR_CHECK_STR(aasTargetInit(&target, bad[ix], NULL, NULL), "server.url has a space or a control character");

  serverStart(false);
  COR_CHECK(aasTargetInit(&target, serverUrl, "Bearer x", NULL) == NULL);
  serverRaw(OK2);
  COR_CHECK_INT(aasRequest(&target, "GET", "/x HTTP/1.1\r\nHost: y\r\n\r\nDELETE /z", NULL, &body, 1000), 0);
  COR_CHECK_STR(aasHttpError(), "the URL has a space or a control character");
  COR_CHECK_STR(serverAsked(), "");
  free(body);
  serverEnd();
}



static int noSocket(int family, int type, int protocol)
{
  (void) family;
  (void) type;
  (void) protocol;
  return -1;
}

static int slowConnect(int fd, const struct sockaddr* addrP, socklen_t len)
{
  (void) fd;
  (void) addrP;
  (void) len;
  errno = EINPROGRESS;                                // what connect says at the end of SO_SNDTIMEO
  return -1;
}

static void* noCalloc(size_t n, size_t size)
{
  (void) n;
  (void) size;
  return NULL;
}

static void* noRealloc(void* p, size_t size)
{
  (void) p;
  (void) size;
  return NULL;
}

//
// fails - a request that has no answer, and why
//
static void fails(AasTarget* targetP, const char* path, const char* why)
{
  char* body;

  COR_CHECK_INT(aasRequest(targetP, "GET", path, NULL, &body, 20000), 0);
  COR_CHECK(body == NULL);
  COR_CHECK_STR(aasHttpError(), why);
}

COR_TEST(aRequestThatCannotBeMade)
{
  static char longPath[9000];
  AasTarget   target;

  serverStart(false);
  COR_CHECK(aasTargetInit(&target, "http://no-such-host.invalid", NULL, NULL) == NULL);
  char* body;
  COR_CHECK_INT(aasRequest(&target, "GET", "/", NULL, &body, 1000), 0);
  COR_CHECK(strncmp(aasHttpError(), "no-such-host.invalid: ", 22) == 0);

  COR_CHECK(aasTargetInit(&target, serverUrl, NULL, NULL) == NULL);
  socketMock = noSocket;
  fails(&target, "/", "no answer");
  socketMock = NULL;
  connectMock = slowConnect;
  fails(&target, "/", "connect: timed out");
  connectMock = NULL;

  memset(longPath, 'p', sizeof(longPath) - 1);
  fails(&target, longPath, "the request could not be sent");

  callocMock = noCalloc;
  fails(&target, "/", "out of memory");
  callocMock   = NULL;
  mallocMock   = noMemory;
  noMemoryFrom = 16 * 1024;                           // the reader
  noMemoryTo   = 17 * 1024;
  fails(&target, "/", "out of memory");
  mallocMock   = NULL;
  reallocMock  = noRealloc;
  serverRaw("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\n1\r\n1\r\n2\r\n0\r\n\r\n");
  fails(&target, "/", "out of memory");
  reallocMock = NULL;

  serverEnd();
  fails(&target, "/", "connect: Connection refused");
}



static SSL_CTX* noCtx(const SSL_METHOD* methodP)
{
  (void) methodP;
  return NULL;
}

static int noPaths(SSL_CTX* ctxP)
{
  (void) ctxP;
  return 0;
}

static void* noSslOf;

static SSL* noSsl(SSL_CTX* ctxP)
{
  return (ctxP == noSslOf) ? NULL : __real_SSL_new(ctxP);   // the server has one of its own
}

static int clientCannotWrite(SSL* sslP, const void* buf, int len)
{
  return (SSL_is_server(sslP) == 1) ? __real_SSL_write(sslP, buf, len) : -1;
}

COR_TEST(tlsFiles)
{
  AasTarget target;

  serverStart(true);

  AasTls bad[] =
  {
    { "/no/such/file", false, NULL, NULL },
    { NULL, true,  "/no/such/file", NULL },
    { NULL, true,  serverPem, "/no/such/file" }
  };
  const char* why[] =
  {
    "server.caFile is no PEM file of CA certificates",
    "server.clientCert is no PEM file of a certificate",
    "server.clientKey is no PEM file of the private key of server.clientCert (not encrypted)"
  };

  for (int ix = 0; ix < 3; ix++)
    COR_CHECK_STR(aasTargetInit(&target, serverUrl, NULL, &bad[ix]), why[ix]);

  SSL_CTX_set_default_verify_pathsMock = noPaths;
  COR_CHECK_STR(aasTargetInit(&target, serverUrl, NULL, NULL), "the system's CA certificates could not be loaded - server.caFile names them");
  SSL_CTX_newMock = noCtx;
  COR_CHECK_STR(aasTargetInit(&target, serverUrl, NULL, NULL), "no TLS context");
  SSL_CTX_newMock = NULL;
  serverEnd();
}



COR_TEST(tlsResponses)
{
  AasTarget target;
  AasTls    tls = { NULL, false, NULL, NULL };

  serverStart(true);
  tls.caFile     = serverPem;
  tls.clientCert = serverPem;                         // the key in the same file

  COR_CHECK(aasTargetInit(&target, serverUrl, NULL, NULL) == NULL);
  fails(&target, "/", "the server's certificate: self-signed certificate");
  aasTargetRelease(&target);

  COR_CHECK(aasTargetInit(&target, serverUrl, NULL, &tls) == NULL);
  answered(&target, OK2, 200, "ok");
  answered(&target, "HTTP/1.1 200 OK\r\n\r\nuntil it closes", 200, "until it closes");
  answered(&target, "HTTP/1.1 200 OK\r\n\r\nuntil it cl" CUT, 0, "the response ended before its end");   // no goodbye: anybody can cut a connection
  answered(&target, "HTTP/1.1 200 OK\r\n\r\nuntil" HOLD, 0, "the response ended before its end");
  noSslOf     = target.sslCtx;
  SSL_newMock = noSsl;
  fails(&target, "/", "no TLS session could be made");
  SSL_newMock   = NULL;
  SSL_writeMock = clientCannotWrite;
  fails(&target, "/", "the request could not be sent");
  SSL_writeMock = NULL;
  aasTargetRelease(&target);

  char url[64];
  snprintf(url, sizeof(url), "https://127.0.0.1:%d", serverPort);   // the certificate is issued to localhost
  COR_CHECK(aasTargetInit(&target, url, NULL, &tls) == NULL);
  fails(&target, "/", "the server's certificate: IP address mismatch");
  aasTargetRelease(&target);
  serverEnd();
}

COR_TEST(tlsToAServerWithout)
{
  AasTarget target;
  char      url[64];
  char*     body;

  serverStart(false);
  snprintf(url, sizeof(url), "https://127.0.0.1:%d", serverPort);
  serverRaw("HTTP/1.1 400 Bad Request\r\n\r\n");
  COR_CHECK(aasTargetInit(&target, url, NULL, NULL) == NULL);
  COR_CHECK_INT(aasRequest(&target, "GET", "/", NULL, &body, 200), 0);
  COR_CHECK(strncmp(aasHttpError(), "TLS handshake: ", 15) == 0);
  aasTargetRelease(&target);
  serverEnd();
}



//
// A server's target: the configured server's host gets its credentials, any other none
//
COR_TEST(whoGetsTheCredentials)
{
  AasTls      tls  = { NULL, true, NULL, NULL };
  AasTargets* tsP  = aasTargetsCreate();
  AasOauth*   oauthP;
  AasTarget   home;
  char        why[256];
  char        url[64];

  serverStart(true);                                  // for its certificate
  tls.clientCert = serverPem;
  COR_CHECK(aasOauth2Init(&oauthP, "http://login/token", "a", "b", NULL, &tls) == NULL);
  COR_CHECK(aasTargetInit(&home, "https://aas.acme.example/api", "Bearer x", &tls) == NULL);
  home.oauthP = oauthP;
  COR_CHECK_INT(aasTargetsHome(tsP, &home, &tls), true);

  AasTarget* sameP = aasTargetOf(tsP, "https://AAS.acme.example:443/registry", why, sizeof(why));   // a host's name is one in any case
  COR_CHECK_STR(sameP->authorization, "Bearer x");
  COR_CHECK(sameP->oauthP == oauthP);
  COR_CHECK_STR(sameP->basePath, "/registry");
  COR_CHECK(aasTargetOf(tsP, "https://AAS.acme.example:443/registry", why, sizeof(why)) == sameP);

  const char* others[] = { "https://aas.acme.example:444", "http://aas.acme.example:443", "https://acme.example" };

  for (int ix = 0; ix < 3; ix++)
  {
    AasTarget* tP = aasTargetOf(tsP, others[ix], why, sizeof(why));
    COR_CHECK_STR(tP->authorization, "");
    COR_CHECK(tP->oauthP == NULL);
  }

  COR_CHECK(aasTargetOf(tsP, "acme.example", why, sizeof(why)) == NULL);
  COR_CHECK_STR(why, "acme.example: url is http[s]://<host>[:<port>][/<base path>]");

  strdupMock = noCopy;
  noCopyOf   = "http://none";
  COR_CHECK(aasTargetOf(tsP, "http://none", why, sizeof(why)) == NULL);
  COR_CHECK_STR(why, "out of memory");
  strdupMock = NULL;

  for (int ix = 4; ix < 64; ix++)
  {
    snprintf(url, sizeof(url), "http://h%d", ix);
    COR_CHECK(aasTargetOf(tsP, url, why, sizeof(why)) != NULL);
  }
  COR_CHECK(aasTargetOf(tsP, "http://h64", why, sizeof(why)) == NULL);
  COR_CHECK_STR(why, "http://h64: more than 64 servers");

  aasTargetsRelease(tsP);
  aasTargetsRelease(NULL);
  aasTargetRelease(&home);
  aasOauth2Release(oauthP);
  aasOauth2Release(NULL);
  serverEnd();
}



//
// OAuth2: the client credentials grant - RFC 6749, 4.4; the client's id and secret as HTTP Basic, each form-encoded, 2.3.1
//
static time_t clock0;

static time_t clockSet(time_t* tP)
{
  (void) tP;
  return clock0;
}

static void token(const char* json)
{
  static char raw[8][8192];
  static int  ix = 0;

  snprintf(raw[ix % 8], sizeof(raw[0]), "HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n%s", (int) strlen(json), json);
  serverRaw(raw[ix++ % 8]);
}

static AasOauth* oauthMake(AasTarget* targetP, const char* scope)
{
  AasOauth* oP;
  char      url[100];

  snprintf(url, sizeof(url), "%s/token", serverUrl);
  COR_CHECK(aasOauth2Init(&oP, url, "coraine 1", "s:\xc3\xa9/~", scope, NULL) == NULL);
  COR_CHECK(aasTargetInit(targetP, serverUrl, NULL, NULL) == NULL);
  targetP->oauthP = oP;
  return oP;
}

//
// asked - a request answered 200; the requests this took: "T" one for a token, "R" the request itself
//
static void asked(AasTarget* targetP, const char* bearer, bool fetched)
{
  char* body;

  serverForget();
  serverRaw(OK2);
  COR_CHECK_INT(aasRequest(targetP, "GET", "/x", NULL, &body, 1000), 200);
  free(body);
  COR_CHECK_STR(serverAsked(), (fetched == true) ? "POST /token grant_type=client_credentials\nGET /x\n" : "GET /x\n");
  COR_CHECK(strstr(serverHead(), bearer) != NULL);
}

COR_TEST(aTokenIsKeptUntilItIsAboutToExpire)
{
  AasTarget target;

  serverStart(false);
  AasOauth* oP = oauthMake(&target, NULL);

  timeMock = clockSet;
  clock0   = 1000000;

  token("{\"access_token\":\"t1\",\"token_type\":\"Bearer\",\"expires_in\":100}");   // a fifth of its life before: at 80
  asked(&target, "Authorization: Bearer t1\r\n", true);
  clock0 += 79;
  asked(&target, "Authorization: Bearer t1\r\n", false);
  clock0 += 1;
  token("{\"access_token\":\"t2\",\"expires_in\":\"3600\"}");                          // at most 30 s before
  asked(&target, "Authorization: Bearer t2\r\n", true);
  clock0 += 3569;
  asked(&target, "Authorization: Bearer t2\r\n", false);
  clock0 += 1;
  token("{\"access_token\":\"t3\",\"expires_in\":10.5}");
  asked(&target, "Authorization: Bearer t3\r\n", true);
  clock0 += 8;
  token("{\"access_token\":\"t4\",\"expires_in\":1e300}");
  asked(&target, "Authorization: Bearer t4\r\n", true);
  clock0 += 900000000;
  asked(&target, "Authorization: Bearer t4\r\n", false);

  aasOauth2Release(oP);
  serverEnd();
}

COR_TEST(aTokenRefused)
{
  AasTarget target;
  char*     body;

  serverStart(false);
  AasOauth* oP = oauthMake(&target, "aas.read a&b");

  token("{\"access_token\":\"t1\"}");                                                     // no expires_in: until it is refused
  serverRaw("HTTP/1.1 401 X\r\nContent-Length: 2\r\n\r\nno");
  token("{\"access_token\":\"t2\"}");
  serverRaw(OK2);
  COR_CHECK_INT(aasRequest(&target, "GET", "/x", NULL, &body, 1000), 200);
  free(body);
  COR_CHECK_STR(serverAsked(), "POST /token grant_type=client_credentials&scope=aas.read+a%26b\nGET /x\n"
                               "POST /token grant_type=client_credentials&scope=aas.read+a%26b\nGET /x\n");

  serverRaw("HTTP/1.1 401 X\r\nContent-Length: 2\r\n\r\nno");                              // twice: the server's answer
  token("{\"access_token\":\"t3\"}");
  serverRaw("HTTP/1.1 401 X\r\nContent-Length: 2\r\n\r\nno");
  COR_CHECK_INT(aasRequest(&target, "GET", "/x", NULL, &body, 1000), 401);
  COR_CHECK_STR(body, "no");
  free(body);

  aasOauth2Release(oP);
  serverEnd();
}

COR_TEST(noTokenToBeHad)
{
  static char longToken[5000] = "{\"access_token\":\"";
  AasTarget   target;

  serverStart(false);
  AasOauth* oP = oauthMake(&target, NULL);

  serverRaw("HTTP/1.1 400 X\r\nContent-Length: 26\r\n\r\n{\"error\":\"invalid_client\"}");
  fails(&target, "/x", "the OAuth2 token endpoint answered 400, no token");
  COR_CHECK(strstr(serverHead(), "Authorization: Basic Y29yYWluZSsxOnMlM0ElQzMlQTklMkZ+\r\nAccept: application/json\r\nContent-Type: application/x-www-form-urlencoded\r\n") != NULL);   // "coraine+1:s%3A%C3%A9%2F~"

  token("{\"access_token\":7}");
  fails(&target, "/x", "the OAuth2 token endpoint answered 200, no access_token");
  token("{\"access_token\":\"\"}");
  fails(&target, "/x", "the OAuth2 token endpoint answered 200, no access_token");
  token("[]");
  fails(&target, "/x", "the OAuth2 token endpoint answered 200, no access_token");
  token("");
  fails(&target, "/x", "the OAuth2 token endpoint answered 200, no access_token");
  token("{\"access_token\":\"a\\r\\nX: y\"}");
  fails(&target, "/x", "the OAuth2 token endpoint gave an access_token that is too long, or more than one line");
  memset(&longToken[17], 'a', 4100);
  strcat(longToken, "\"}");
  token(longToken);
  fails(&target, "/x", "the OAuth2 token endpoint gave an access_token that is too long, or more than one line");
  serverRaw("");
  fails(&target, "/x", "the OAuth2 token endpoint: no HTTP response");
  callocMock = noCalloc;
  fails(&target, "/x", "out of memory");
  callocMock = NULL;

  aasOauth2Release(oP);
  serverEnd();
}

COR_TEST(oauth2IsChecked)
{
  AasOauth*   oP;
  AasTls      tls = { "/no/such/file", false, NULL, NULL };
  static char longText[1100];

  memset(longText, 'a', sizeof(longText) - 1);
  COR_CHECK_STR(aasOauth2Init(&oP, "login", "a", "b", NULL, NULL), "server.oauth2.tokenUrl is http[s]://<host>[:<port>]/<path>");
  COR_CHECK_STR(aasOauth2Init(&oP, "https://login", "a", "b", NULL, &tls), "server.caFile is no PEM file of CA certificates");
  COR_CHECK_STR(aasOauth2Init(&oP, "https://login", longText, "b", NULL, NULL), "server.oauth2: the client id or its secret is too long");
  COR_CHECK_STR(aasOauth2Init(&oP, "http://login", "a", longText, NULL, NULL), "server.oauth2: the client id or its secret is too long");
  longText[509] = 0;
  COR_CHECK_STR(aasOauth2Init(&oP, "http://login", &longText[509 - 253], longText, NULL, NULL), "server.oauth2: the client id or its secret is too long");   // each of them fits, not the two in base64
  longText[509] = 'a';
  COR_CHECK_STR(aasOauth2Init(&oP, "http://login", "a", "b", longText, NULL), "server.oauth2.scope is too long");
  callocMock = noCalloc;
  COR_CHECK_STR(aasOauth2Init(&oP, "http://login", "a", "b", NULL, NULL), "out of memory");
  COR_CHECK(oP == NULL);
}
