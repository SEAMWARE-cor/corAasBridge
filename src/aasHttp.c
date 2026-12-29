//
// FILE            aasHttp.c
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
// HTTP/1.1 to an AAS server - see header.
//
#define _GNU_SOURCE                                   // strcasestr
#include <ctype.h>                                    // isxdigit
#include <errno.h>                                    // errno, EINTR, EINPROGRESS
#include <netdb.h>                                    // getaddrinfo
#include <pthread.h>                                  // pthread_mutex_*
#include <stdbool.h>                                  // bool
#include <stdio.h>                                    // snprintf, sscanf
#include <stdlib.h>                                   // malloc, realloc, free, strtol
#include <string.h>                                   // strlen, strncasecmp, memcpy, memmove
#include <strings.h>                                  // strncasecmp
#include <sys/socket.h>                               // socket, connect, setsockopt
#include <sys/time.h>                                 // struct timeval
#include <time.h>                                     // time
#include <unistd.h>                                   // close

#include <openssl/err.h>                              // ERR_*
#include <openssl/ssl.h>                              // SSL_*
#include <openssl/x509.h>                             // X509_verify_cert_error_string

#include "corAlloc/CorAlloc.h"                        // CorAlloc
#include "corAlloc/corAllocBufferInit.h"              // corAllocBufferInit
#include "corAlloc/corAllocBufferReset.h"             // corAllocBufferReset
#include "corJson/CorJson.h"                          // CorJson
#include "corJson/corJsonCreate.h"                    // corJsonCreate
#include "corJson/corJsonParse.h"                     // corJsonParse
#include "corTree/CorNode.h"                          // CorNode
#include "corTree/corTreeLookup.h"                    // corTreeLookup

#include "aasHttp.h"                                  // Own interface



//
// BODY_MAX - the largest response body read: one submodel, read whole
//
#define BODY_MAX  (16 * 1024 * 1024)



//
// HEAD_LINES_MAX - the most header lines read of an answer, its interim responses' included: a server that never ends
//                  them would keep the thread for good (each read has a timeout, the answer has none)
//
#define HEAD_LINES_MAX  1000



// -----------------------------------------------------------------------------
//
// error - why this thread's last request had no answer
//
static __thread char error[512];



// -----------------------------------------------------------------------------
//
// isOneToken - no space, no control character: a URL goes into the request's first line and its Host header as it is. One from
// outside - an Operation's endpoint, a registry's href - with a line break in it would write headers, or a request, of
// its own, with the Bridge's credentials
//
static bool isOneToken(const char* s)
{
  for (; *s != 0; s++)
  {
    if (((unsigned char) *s <= ' ') || (*s == 0x7F))
      return false;
  }

  return true;
}



// -----------------------------------------------------------------------------
//
// Conn - one connection: a socket, and its TLS session when the server is https
//
typedef struct Conn
{
  int   fd;
  SSL*  ssl;
} Conn;



// -----------------------------------------------------------------------------
//
// Reader - what has been read of a response and not yet consumed
//
typedef struct Reader
{
  Conn*  connP;
  char   buf[16 * 1024];
  int    len;
  int    pos;
  int    heads;                                       // header lines so far, and interim responses
} Reader;



// -----------------------------------------------------------------------------
//
// aasTargetInit -
//
const char* aasTargetInit(AasTarget* tP, const char* url, const char* authorization, const AasTls* tlsP)
{
  static const AasTls tlsDefault = { NULL, false, NULL, NULL };

  if (tlsP == NULL)
    tlsP = &tlsDefault;

  memset(tP, 0, sizeof(AasTarget));

  const char* rest;

  if (isOneToken(url) == false)
    return "server.url has a space or a control character";

  if (strncmp(url, "https://", 8) == 0)
  {
    tP->tls  = true;
    tP->port = 443;
    rest     = &url[8];
  }
  else if (strncmp(url, "http://", 7) == 0)
  {
    tP->port = 80;
    rest     = &url[7];
  }
  else
    return "server.url is http[s]://<host>[:<port>][/<base path>]";

  int hostLen = 0;

  while ((rest[hostLen] != 0) && (rest[hostLen] != ':') && (rest[hostLen] != '/'))
    hostLen++;

  if ((hostLen == 0) || (hostLen >= (int) sizeof(tP->host)))
    return "server.url has no host";

  memcpy(tP->host, rest, hostLen);
  tP->host[hostLen] = 0;
  rest = &rest[hostLen];

  if (*rest == ':')
  {
    char* end  = NULL;
    long  port = strtol(&rest[1], &end, 10);

    if ((port <= 0) || (port > 65535) || ((*end != 0) && (*end != '/')))
      return "server.url has a port that is no TCP port";

    tP->port = (int) port;
    rest     = end;
  }

  //
  // The base path - where the server's API is rooted ("/api/v3.0" for some), without a last '/'
  //
  size_t baseLen = strlen(rest);

  while ((baseLen > 0) && (rest[baseLen - 1] == '/'))
    baseLen--;

  if (baseLen >= sizeof(tP->basePath))
    return "server.url has a base path that is too long";

  memcpy(tP->basePath, rest, baseLen);
  tP->basePath[baseLen] = 0;

  if (authorization != NULL)
  {
    if ((strlen(authorization) >= sizeof(tP->authorization)) || (strpbrk(authorization, "\r\n") != NULL))
      return "the Authorization header (server.authorizationEnv) is too long, or more than one line";

    strcpy(tP->authorization, authorization);
  }

  if (tP->tls == false)
    return NULL;

  SSL_CTX* ctxP = SSL_CTX_new(TLS_client_method());

  if (ctxP == NULL)
    return "no TLS context";

  if (tlsP->insecure == true)
    SSL_CTX_set_verify(ctxP, SSL_VERIFY_NONE, NULL);
  else
  {
    const char* caFile = tlsP->caFile;
    bool        loaded = (caFile != NULL) ? (SSL_CTX_load_verify_locations(ctxP, caFile, NULL) == 1) : (SSL_CTX_set_default_verify_paths(ctxP) == 1);

    if (loaded == false)
    {
      SSL_CTX_free(ctxP);
      return (caFile != NULL) ? "server.caFile is no PEM file of CA certificates" : "the system's CA certificates could not be loaded - server.caFile names them";
    }

    SSL_CTX_set_verify(ctxP, SSL_VERIFY_PEER, NULL);
    tP->verifyHost = true;
  }

  //
  // Mutual TLS: the plugin's certificate, shown when the server asks for one
  //
  if (tlsP->clientCert != NULL)
  {
    const char* keyFile = (tlsP->clientKey != NULL) ? tlsP->clientKey : tlsP->clientCert;

    if (SSL_CTX_use_certificate_chain_file(ctxP, tlsP->clientCert) != 1)
    {
      SSL_CTX_free(ctxP);
      return "server.clientCert is no PEM file of a certificate";
    }

    if ((SSL_CTX_use_PrivateKey_file(ctxP, keyFile, SSL_FILETYPE_PEM) != 1) || (SSL_CTX_check_private_key(ctxP) != 1))
    {
      SSL_CTX_free(ctxP);
      return "server.clientKey is no PEM file of the private key of server.clientCert (not encrypted)";
    }
  }

  tP->sslCtx = ctxP;
  return NULL;
}



// -----------------------------------------------------------------------------
//
// aasTargetRelease -
//
void aasTargetRelease(AasTarget* tP)
{
  if (tP->sslCtx != NULL)
    SSL_CTX_free((SSL_CTX*) tP->sslCtx);
  tP->sslCtx = NULL;
}



// -----------------------------------------------------------------------------
//
// connClose -
//
static void connClose(Conn* cP)
{
  if (cP->ssl != NULL)
  {
    SSL_shutdown(cP->ssl);
    SSL_free(cP->ssl);
    cP->ssl = NULL;
  }

  if (cP->fd >= 0)
    close(cP->fd);
  cP->fd = -1;
}



// -----------------------------------------------------------------------------
//
// connOpen - connected, and the TLS handshake done; every read and write times out after timeoutMs
//
static bool connOpen(AasTarget* tP, Conn* cP, int timeoutMs)
{
  struct addrinfo  hints;
  struct addrinfo* resP = NULL;
  char             port[16];

  cP->fd  = -1;
  cP->ssl = NULL;

  memset(&hints, 0, sizeof(hints));
  hints.ai_family   = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  snprintf(port, sizeof(port), "%d", tP->port);

  int gai = getaddrinfo(tP->host, port, &hints, &resP);

  if (gai != 0)
  {
    snprintf(error, sizeof(error), "%.200s: %s", tP->host, gai_strerror(gai));
    return false;
  }

  struct timeval tv = { timeoutMs / 1000, (timeoutMs % 1000) * 1000 };

  for (struct addrinfo* aP = resP; (aP != NULL) && (cP->fd < 0); aP = aP->ai_next)
  {
    int fd = socket(aP->ai_family, aP->ai_socktype, aP->ai_protocol);

    if (fd < 0)
      continue;

    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, aP->ai_addr, aP->ai_addrlen) == 0)
      cP->fd = fd;
    else
    {
      snprintf(error, sizeof(error), "connect: %s", (errno == EINPROGRESS) ? "timed out" : strerror(errno));   // SO_SNDTIMEO's
      close(fd);
    }
  }

  freeaddrinfo(resP);

  if (cP->fd < 0)
    return false;

  if (tP->tls == false)
    return true;

  cP->ssl = SSL_new((SSL_CTX*) tP->sslCtx);

  if ((cP->ssl == NULL) || (SSL_set_fd(cP->ssl, cP->fd) != 1) ||
      ((tP->verifyHost == true) && (SSL_set1_host(cP->ssl, tP->host) != 1)))   // the certificate must be issued to the host's name
  {
    snprintf(error, sizeof(error), "no TLS session could be made");
    ERR_clear_error();
    connClose(cP);
    return false;
  }

  SSL_set_tlsext_host_name(cP->ssl, tP->host);

  if (SSL_connect(cP->ssl) != 1)
  {
    long verify = SSL_get_verify_result(cP->ssl);

    if (verify != X509_V_OK)
      snprintf(error, sizeof(error), "the server's certificate: %s", X509_verify_cert_error_string(verify));
    else
      snprintf(error, sizeof(error), "TLS handshake: %s", ERR_reason_error_string(ERR_peek_last_error()) ? ERR_reason_error_string(ERR_peek_last_error()) : "failed");

    ERR_clear_error();
    connClose(cP);
    return false;
  }

  return true;
}



// -----------------------------------------------------------------------------
//
// connRead - >0 bytes read, 0 closed, -1 failed - or nothing within the timeout
//
static int connRead(Conn* cP, char* buf, int size)
{
  int n;

  if (cP->ssl == NULL)
  {
    while (((n = (int) recv(cP->fd, buf, size, 0)) < 0) && (errno == EINTR))
      ;

    return n;
  }

  if ((n = SSL_read(cP->ssl, buf, size)) > 0)
    return n;

  int e = SSL_get_error(cP->ssl, n);

  ERR_clear_error();
  return (e == SSL_ERROR_ZERO_RETURN) ? 0 : -1;
}



// -----------------------------------------------------------------------------
//
// connWrite - all of it; false: failed
//
static bool connWrite(Conn* cP, const char* buf, int len)
{
  while (len > 0)
  {
    int n = (cP->ssl != NULL) ? SSL_write(cP->ssl, buf, len) : (int) send(cP->fd, buf, len, MSG_NOSIGNAL);

    if (n <= 0)
    {
      ERR_clear_error();
      return false;
    }

    buf += n;
    len -= n;
  }

  return true;
}



// -----------------------------------------------------------------------------
//
// readerFill - more into the buffer; as connRead
//
static int readerFill(Reader* rP)
{
  if (rP->pos > 0)
  {
    memmove(rP->buf, &rP->buf[rP->pos], rP->len - rP->pos);
    rP->len -= rP->pos;
    rP->pos  = 0;
  }

  if (rP->len >= (int) sizeof(rP->buf))
    return -1;                                        // a line longer than the buffer

  int n = connRead(rP->connP, &rP->buf[rP->len], sizeof(rP->buf) - rP->len);

  if (n > 0)
    rP->len += n;

  return n;
}



// -----------------------------------------------------------------------------
//
// readLine - one line, without its CRLF; its length, or -1 (closed, failed, too long)
//
static int readLine(Reader* rP, char* line, int size)
{
  for (;;)
  {
    for (int ix = rP->pos; ix < rP->len; ix++)
    {
      if (rP->buf[ix] != '\n')
        continue;

      int len = ix - rP->pos;

      if ((len > 0) && (rP->buf[ix - 1] == '\r'))
        len--;

      if (len >= size)
        return -1;

      memcpy(line, &rP->buf[rP->pos], len);
      line[len] = 0;
      rP->pos   = ix + 1;
      return len;
    }

    if (readerFill(rP) <= 0)
      return -1;
  }
}



// -----------------------------------------------------------------------------
//
// readBytes - up to n bytes of what is buffered, reading when nothing is; how many (0: closed, -1 failed)
//
static int readBytes(Reader* rP, char* out, int n)
{
  if (rP->pos == rP->len)
  {
    int r = readerFill(rP);

    if (r <= 0)
      return r;
  }

  int have = rP->len - rP->pos;
  int take = (have < n) ? have : n;

  memcpy(out, &rP->buf[rP->pos], take);
  rP->pos += take;
  return take;
}



// -----------------------------------------------------------------------------
//
// Body - a response's body, malloc'd
//
typedef struct Body
{
  char*        buf;
  int          len;
  int          size;                                  // of buf
  const char*  why;                                   // not NULL: not all of it is here, and why
} Body;



// -----------------------------------------------------------------------------
//
// bodyAdd - bytes of the body
//
static bool bodyAdd(Body* bP, const char* bytes, int n)
{
  if (bP->len + n > BODY_MAX)
  {
    bP->why = "the response is larger than 16 MiB";
    return false;
  }

  if (bP->len + n >= bP->size)
  {
    int   size = (bP->len + n >= 2 * bP->size) ? bP->len + n + 1 : 2 * bP->size;   // doubled: a copy a chunk is too many
    char* b    = realloc(bP->buf, size);

    if (b == NULL)
    {
      bP->why = "out of memory";
      return false;
    }

    bP->buf  = b;
    bP->size = size;
  }

  memcpy(&bP->buf[bP->len], bytes, n);
  bP->len         += n;
  bP->buf[bP->len] = 0;
  return true;
}



// -----------------------------------------------------------------------------
//
// chunkedRead - a chunked body to bP; false: it ended before its last chunk
//
static bool chunkedRead(Reader* rP, Body* bP)
{
  char line[4096];
  char chunk[4096];

  for (;;)
  {
    if ((readLine(rP, line, sizeof(line)) < 0) || (isxdigit((unsigned char) line[0]) == 0))
      return false;

    long size = strtol(line, NULL, 16);

    if (size == 0)
      return true;

    while (size > 0)
    {
      int n = readBytes(rP, chunk, (size < (long) sizeof(chunk)) ? (int) size : (int) sizeof(chunk));

      if ((n <= 0) || (bodyAdd(bP, chunk, n) == false))   // no more of what is not kept: it may have no end
        return false;

      size -= n;
    }

    if (readLine(rP, line, sizeof(line)) != 0)        // the CRLF after a chunk
      return false;
  }
}



// -----------------------------------------------------------------------------
//
// plainRead - a body of contentLength bytes, or (-1) all there is until the server closes; false: it ended before
//
static bool plainRead(Reader* rP, Body* bP, long contentLength)
{
  char chunk[4096];
  long left = contentLength;

  while (left != 0)
  {
    int n = readBytes(rP, chunk, ((left > 0) && (left < (long) sizeof(chunk))) ? (int) left : (int) sizeof(chunk));

    if (n <= 0)
      return (n == 0) && (left < 0);

    if (bodyAdd(bP, chunk, n) == false)
      return false;

    if (left > 0)
      left -= n;
  }

  return true;
}



// -----------------------------------------------------------------------------
//
// headRead - a response's status line and headers: the status, 0 when there is no such thing (why in error)
//
static int headRead(Reader* rP, long* contentLengthP, bool* chunkedP)
{
  char line[4096];
  int  status = 0;
  int  len;

  *contentLengthP = -1;
  *chunkedP       = false;

  if (rP->heads > HEAD_LINES_MAX)
  {
    snprintf(error, sizeof(error), "the response has more than %d header lines", HEAD_LINES_MAX);
    return 0;
  }

  if ((readLine(rP, line, sizeof(line)) < 0) || (sscanf(line, "HTTP/%*d.%*d %d", &status) != 1) || (status < 100))
  {
    snprintf(error, sizeof(error), "no HTTP response");
    return 0;
  }

  while ((len = readLine(rP, line, sizeof(line))) > 0)
  {
    if (++rP->heads > HEAD_LINES_MAX)
    {
      snprintf(error, sizeof(error), "the response has more than %d header lines", HEAD_LINES_MAX);
      return 0;
    }

    if (strncasecmp(line, "Content-Length:", 15) == 0)
      *contentLengthP = strtol(&line[15], NULL, 10);
    else if ((strncasecmp(line, "Transfer-Encoding:", 18) == 0) && (strcasestr(&line[18], "chunked") != NULL))
      *chunkedP = true;
  }

  if (len < 0)
  {
    snprintf(error, sizeof(error), "the response ended before its end");
    return 0;
  }

  return status;
}



// -----------------------------------------------------------------------------
//
// exchange - the request sent and its response read: the status, the body to bP. 0: no response, or not all of it
// (a value cut short is another value)
//
static int exchange(AasTarget* tP, const char* method, const char* path, const char* body, const char* contentType, const char* authorization, const char* accept, Body* bP, int timeoutMs)
{
  Conn conn;

  error[0] = 0;

  if (isOneToken(path) == false)
  {
    snprintf(error, sizeof(error), "the URL has a space or a control character");
    return 0;
  }

  if (connOpen(tP, &conn, timeoutMs) == false)
    return 0;

  int   bodyLen = (body != NULL) ? (int) strlen(body) : 0;
  char  auth[4096 + 32] = "";
  char  type[256]       = "";
  char  port[16]        = "";
  char  head[8192];

  if ((authorization != NULL) && (authorization[0] != 0))
    snprintf(auth, sizeof(auth), "Authorization: %s\r\n", authorization);

  if (body != NULL)
    snprintf(type, sizeof(type), "Content-Type: %s\r\n", contentType);

  if (tP->port != ((tP->tls == true) ? 443 : 80))     // in the Host header but when it is the scheme's (RFC 9110, 7.2)
    snprintf(port, sizeof(port), ":%d", tP->port);

  int   headLen = snprintf(head, sizeof(head),
                           "%s %s%s HTTP/1.1\r\nHost: %s%s\r\n%sAccept: %s\r\n%sContent-Length: %d\r\nConnection: close\r\n\r\n",
                           method, tP->basePath, path, tP->host, port, auth, accept, type, bodyLen);

  if ((headLen >= (int) sizeof(head)) || (connWrite(&conn, head, headLen) == false) || ((bodyLen > 0) && (connWrite(&conn, body, bodyLen) == false)))
  {
    snprintf(error, sizeof(error), "the request could not be sent");
    connClose(&conn);
    return 0;
  }

  Reader* rP = malloc(sizeof(Reader));

  if (rP == NULL)
  {
    snprintf(error, sizeof(error), "out of memory");
    connClose(&conn);
    return 0;
  }

  rP->connP = &conn;
  rP->len   = 0;
  rP->pos   = 0;
  rP->heads = 0;

  long contentLength;
  bool chunked;
  int  status = headRead(rP, &contentLength, &chunked);

  while ((status >= 100) && (status <= 199))          // an interim response: the final one comes after it (RFC 9110, 15.2)
  {
    rP->heads++;
    status = headRead(rP, &contentLength, &chunked);
  }

  if ((status != 0) && (status != 204) && (status != 304))   // neither of the two has a body
  {
    bool whole = (chunked == true) ? chunkedRead(rP, bP) : plainRead(rP, bP, contentLength);

    if (whole == false)
    {
      snprintf(error, sizeof(error), "%s", (bP->why != NULL) ? bP->why : "the response ended before its end");
      status = 0;
    }
  }

  free(rP);
  connClose(&conn);
  return status;
}



// -----------------------------------------------------------------------------
//
// AasTargets - a Bridge's servers' targets aasTargetOf made, by base URL; home, its configured server's
//
struct AasTargets
{
  pthread_mutex_t  mutex;
  AasTarget        home;
  AasTls           tls;                               // its strings strdup'd
  int              count;
  char*            urlV[64];
  AasTarget*       targetV[64];
};



// -----------------------------------------------------------------------------
//
// aasTargetsCreate -
//
AasTargets* aasTargetsCreate(void)
{
  AasTargets* tsP = calloc(1, sizeof(AasTargets));

  if (tsP != NULL)
    pthread_mutex_init(&tsP->mutex, NULL);

  return tsP;
}



// -----------------------------------------------------------------------------
//
// aasTlsCopy - toP all NULL before; what was copied when there is no memory for the rest is aasTlsRelease's
//
bool aasTlsCopy(AasTls* toP, const AasTls* fromP)
{
  toP->insecure   = fromP->insecure;
  toP->caFile     = (fromP->caFile     != NULL) ? strdup(fromP->caFile)     : NULL;
  toP->clientCert = (fromP->clientCert != NULL) ? strdup(fromP->clientCert) : NULL;
  toP->clientKey  = (fromP->clientKey  != NULL) ? strdup(fromP->clientKey)  : NULL;

  return ((fromP->caFile     == NULL) || (toP->caFile     != NULL)) &&
         ((fromP->clientCert == NULL) || (toP->clientCert != NULL)) &&
         ((fromP->clientKey  == NULL) || (toP->clientKey  != NULL));
}



// -----------------------------------------------------------------------------
//
// aasTlsRelease -
//
void aasTlsRelease(AasTls* tlsP)
{
  if (tlsP->caFile     != NULL) free((char*) tlsP->caFile);
  if (tlsP->clientCert != NULL) free((char*) tlsP->clientCert);
  if (tlsP->clientKey  != NULL) free((char*) tlsP->clientKey);
}



// -----------------------------------------------------------------------------
//
// aasTargetsHome -
//
bool aasTargetsHome(AasTargets* tsP, const AasTarget* homeP, const AasTls* tlsP)
{
  pthread_mutex_lock(&tsP->mutex);

  tsP->home            = *homeP;
  tsP->home.sslCtx     = NULL;                        // not ours: the host, port, scheme and credentials only
  bool ok              = aasTlsCopy(&tsP->tls, tlsP);

  pthread_mutex_unlock(&tsP->mutex);
  return ok;
}



// -----------------------------------------------------------------------------
//
// aasTargetOf -
//
AasTarget* aasTargetOf(AasTargets* tsP, const char* baseUrl, char* whyBuf, int whyLen)
{
  AasTarget* tP = NULL;

  pthread_mutex_lock(&tsP->mutex);

  for (int ix = 0; ix < tsP->count; ix++)
  {
    if (strcmp(tsP->urlV[ix], baseUrl) == 0)
    {
      tP = tsP->targetV[ix];
      break;
    }
  }

  if (tP == NULL)
  {
    AasTarget   probe;
    AasTls      other = { tsP->tls.caFile, tsP->tls.insecure, NULL, NULL };
    const char* why   = aasTargetInit(&probe, baseUrl, NULL, &other);
    bool        home  = (why == NULL) && (strcasecmp(probe.host, tsP->home.host) == 0) && (probe.port == tsP->home.port) && (probe.tls == tsP->home.tls);

    //
    // The configured server's host: its credentials, and the plugin's certificate
    //
    if ((home == true) && (tsP->tls.clientCert != NULL))
    {
      aasTargetRelease(&probe);
      why = aasTargetInit(&probe, baseUrl, NULL, &tsP->tls);
    }

    if ((why == NULL) && (home == true))
    {
      snprintf(probe.authorization, sizeof(probe.authorization), "%s", tsP->home.authorization);
      probe.oauthP = tsP->home.oauthP;
    }

    if (why != NULL)
      snprintf(whyBuf, whyLen, "%s: %s", baseUrl, (strncmp(why, "server.url ", 11) == 0) ? &why[7] : why);   // not server.url's fault
    else if (tsP->count >= (int) (sizeof(tsP->targetV) / sizeof(tsP->targetV[0])))
    {
      snprintf(whyBuf, whyLen, "%s: more than %d servers", baseUrl, tsP->count);
      aasTargetRelease(&probe);
    }
    else if (((tP = malloc(sizeof(AasTarget))) == NULL) || ((tsP->urlV[tsP->count] = strdup(baseUrl)) == NULL))
    {
      snprintf(whyBuf, whyLen, "out of memory");
      aasTargetRelease(&probe);
      free(tP);
      tP = NULL;
    }
    else
    {
      *tP = probe;
      tsP->targetV[tsP->count++] = tP;
    }
  }

  pthread_mutex_unlock(&tsP->mutex);
  return tP;
}



// -----------------------------------------------------------------------------
//
// aasTargetsRelease -
//
void aasTargetsRelease(AasTargets* tsP)
{
  if (tsP == NULL)
    return;

  pthread_mutex_lock(&tsP->mutex);

  for (int ix = 0; ix < tsP->count; ix++)
  {
    aasTargetRelease(tsP->targetV[ix]);
    free(tsP->targetV[ix]);
    free(tsP->urlV[ix]);
  }

  aasTlsRelease(&tsP->tls);

  pthread_mutex_unlock(&tsP->mutex);
  pthread_mutex_destroy(&tsP->mutex);
  free(tsP);
}



// -----------------------------------------------------------------------------
//
// AasOauth - the OAuth2 client credentials grant: the token endpoint, the request for a token, the token
//
struct AasOauth
{
  pthread_mutex_t  mutex;
  AasTarget        endpoint;                          // the token endpoint, its path the base path
  char             basic[1024];                       // "Basic <base64 of id:secret>"
  char             body[1024];                        // "grant_type=client_credentials[&scope=...]"
  char             token[4096];                       // "Bearer <access_token>"; "": none
  time_t           until;                             // fetched again from then on; 0: when a request is refused
  int              generation;                        // which token: a 401 drops only the one it was sent with
};



// -----------------------------------------------------------------------------
//
// formEncode - application/x-www-form-urlencoded, into out; false: does not fit
//
static bool formEncode(const char* in, char* out, int size)
{
  static const char hex[] = "0123456789ABCDEF";
  int               o     = 0;

  for (const unsigned char* p = (const unsigned char*) in; *p != 0; p++)
  {
    if (o + 4 > size)
      return false;

    if (((*p >= 'A') && (*p <= 'Z')) || ((*p >= 'a') && (*p <= 'z')) || ((*p >= '0') && (*p <= '9')) || (strchr("-._~", *p) != NULL))
      out[o++] = *p;
    else if (*p == ' ')
      out[o++] = '+';
    else
    {
      out[o++] = '%';
      out[o++] = hex[*p >> 4];
      out[o++] = hex[*p & 0xF];
    }
  }

  out[o] = 0;
  return true;
}



// -----------------------------------------------------------------------------
//
// base64 - standard alphabet, padded, into out; false: does not fit
//
static bool base64(const char* in, char* out, int size)
{
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const unsigned char* p   = (const unsigned char*) in;
  int                  len = strlen(in);

  if ((len + 2) / 3 * 4 + 1 > size)
    return false;

  int o = 0;

  for (int ix = 0; ix < len; ix += 3)
  {
    unsigned int n = p[ix] << 16;

    if (ix + 1 < len) n |= p[ix + 1] << 8;
    if (ix + 2 < len) n |= p[ix + 2];

    out[o++] = alphabet[(n >> 18) & 63];
    out[o++] = alphabet[(n >> 12) & 63];
    out[o++] = (ix + 1 < len) ? alphabet[(n >> 6) & 63] : '=';
    out[o++] = (ix + 2 < len) ? alphabet[n & 63] : '=';
  }

  out[o] = 0;
  return true;
}



// -----------------------------------------------------------------------------
//
// aasOauth2Init -
//
const char* aasOauth2Init(AasOauth** oauthPP, const char* tokenUrl, const char* clientId, const char* clientSecret, const char* scope, const AasTls* tlsP)
{
  char        id[256];
  char        secret[512];
  char        pair[1024];
  const char* why = NULL;
  AasOauth*   oP  = calloc(1, sizeof(AasOauth));

  *oauthPP = NULL;

  if (oP == NULL)
    return "out of memory";

  if ((why = aasTargetInit(&oP->endpoint, tokenUrl, NULL, tlsP)) != NULL)
  {
    free(oP);
    return (strncmp(why, "server.url", 10) == 0) ? "server.oauth2.tokenUrl is http[s]://<host>[:<port>]/<path>" : why;
  }

  if ((formEncode(clientId, id, sizeof(id)) == false) || (formEncode(clientSecret, secret, sizeof(secret)) == false))
    why = "server.oauth2: the client id or its secret is too long";
  else
  {
    snprintf(pair, sizeof(pair), "%s:%s", id, secret);
    strcpy(oP->basic, "Basic ");

    if (base64(pair, &oP->basic[6], sizeof(oP->basic) - 6) == false)
      why = "server.oauth2: the client id or its secret is too long";
  }

  strcpy(oP->body, "grant_type=client_credentials");

  if ((why == NULL) && (scope != NULL))
  {
    char encoded[900];

    if (formEncode(scope, encoded, sizeof(encoded)) == false)
      why = "server.oauth2.scope is too long";
    else
      snprintf(&oP->body[strlen(oP->body)], sizeof(oP->body) - strlen(oP->body), "&scope=%s", encoded);
  }

  if (why != NULL)
  {
    aasTargetRelease(&oP->endpoint);
    free(oP);
    return why;
  }

  pthread_mutex_init(&oP->mutex, NULL);
  *oauthPP = oP;
  return NULL;
}



// -----------------------------------------------------------------------------
//
// aasOauth2Release -
//
void aasOauth2Release(AasOauth* oP)
{
  if (oP == NULL)
    return;

  aasTargetRelease(&oP->endpoint);
  memset(oP->basic, 0, sizeof(oP->basic));
  memset(oP->token, 0, sizeof(oP->token));
  pthread_mutex_destroy(&oP->mutex);
  free(oP);
}



// -----------------------------------------------------------------------------
//
// tokenFetch - a token from the endpoint (the mutex held): { "access_token", "token_type", "expires_in" }
//
static bool tokenFetch(AasOauth* oP, int timeoutMs)
{
  Body* bP = calloc(1, sizeof(Body));

  if (bP == NULL)
  {
    snprintf(error, sizeof(error), "out of memory");
    return false;
  }

  int status = exchange(&oP->endpoint, "POST", "", oP->body, "application/x-www-form-urlencoded", oP->basic, "application/json", bP, timeoutMs);

  if (status == 0)
  {
    char why[400];

    snprintf(why, sizeof(why), "%.399s", error);
    snprintf(error, sizeof(error), "the OAuth2 token endpoint: %.400s", (why[0] != 0) ? why : "no answer");
    free(bP->buf);
    free(bP);
    return false;
  }

  CorAlloc    ka;
  CorJson     cj;
  char        kaBuf[8 * 1024];
  CorNode*    rootP   = NULL;
  bool        ok      = false;

  corAllocBufferInit(&ka, kaBuf, sizeof(kaBuf), 16 * 1024, NULL, "aas oauth2");
  corJsonCreate(&cj, &ka);

  if ((status == 200) && (bP->buf != NULL))
    rootP = corJsonParse(&cj, bP->buf);

  CorNode* tokenP   = ((rootP != NULL) && (rootP->type == CorObject)) ? corTreeLookup(rootP, "access_token") : NULL;
  CorNode* expiresP = ((rootP != NULL) && (rootP->type == CorObject)) ? corTreeLookup(rootP, "expires_in")   : NULL;

  if ((tokenP == NULL) || (tokenP->type != CorString) || (tokenP->value.s[0] == 0))
    snprintf(error, sizeof(error), "the OAuth2 token endpoint answered %d, %s", status, (status == 200) ? "no access_token" : "no token");
  else if ((strlen(tokenP->value.s) + 8 > sizeof(oP->token)) || (strpbrk(tokenP->value.s, "\r\n") != NULL))
    snprintf(error, sizeof(error), "the OAuth2 token endpoint gave an access_token that is too long, or more than one line");
  else
  {
    //
    // The token is sent as a bearer token (RFC 6750) - the only token_type the grant gives in practice.
    // Fetched again a fifth of its life (at most 30 s) before it expires; no expires_in: when refused
    //
    double seconds = 0;

    if ((expiresP != NULL) && (expiresP->type == CorInt))
      seconds = (double) expiresP->value.i;
    else if ((expiresP != NULL) && (expiresP->type == CorFloat))
      seconds = expiresP->value.f;
    else if ((expiresP != NULL) && (expiresP->type == CorString))
      seconds = strtod(expiresP->value.s, NULL);

    long expires = (seconds < 1) ? 0 : (seconds < 1e9) ? (long) seconds : 1000000000;   // 1e9 s: 31 years

    snprintf(oP->token, sizeof(oP->token), "Bearer %s", tokenP->value.s);
    oP->until = (expires > 0) ? time(NULL) + expires - ((expires / 5 < 30) ? expires / 5 : 30) : 0;
    oP->generation++;
    ok = true;
  }

  corAllocBufferReset(&ka, false);
  free(bP->buf);
  free(bP);
  return ok;
}



// -----------------------------------------------------------------------------
//
// tokenGet - the Authorization for a request, and which token it is; fetched when there is none, or it is
// about to expire. false: no token to be had (why in error)
//
static bool tokenGet(AasOauth* oP, char* out, int size, int* generationP, int timeoutMs)
{
  bool ok = true;

  pthread_mutex_lock(&oP->mutex);

  if ((oP->token[0] == 0) || ((oP->until != 0) && (time(NULL) >= oP->until)))
    ok = tokenFetch(oP, timeoutMs);

  if (ok == true)
  {
    snprintf(out, size, "%s", oP->token);
    *generationP = oP->generation;
  }

  pthread_mutex_unlock(&oP->mutex);
  return ok;
}



// -----------------------------------------------------------------------------
//
// tokenDrop - a request with token 'generation' answered 401: that token no longer used (a newer one stays)
//
static void tokenDrop(AasOauth* oP, int generation)
{
  pthread_mutex_lock(&oP->mutex);

  if (oP->generation == generation)
    oP->token[0] = 0;

  pthread_mutex_unlock(&oP->mutex);
}



// -----------------------------------------------------------------------------
//
// aasRequest -
//
int aasRequest(AasTarget* tP, const char* method, const char* path, const char* body, char** bodyP, int timeoutMs)
{
  *bodyP = NULL;

  for (int attempt = 0; ; attempt++)
  {
    char        bearer[4096];                       // as AasOauth.token
    int         generation    = 0;
    const char* authorization = tP->authorization;

    if (tP->oauthP != NULL)
    {
      if (tokenGet(tP->oauthP, bearer, sizeof(bearer), &generation, timeoutMs) == false)
        return 0;

      authorization = bearer;
    }

    Body* bP = calloc(1, sizeof(Body));

    if (bP == NULL)
    {
      snprintf(error, sizeof(error), "out of memory");
      return 0;
    }

    int status = exchange(tP, method, path, body, "application/json", authorization, "application/json", bP, timeoutMs);

    //
    // 401 with the token: it is no longer taken (revoked, expired early) - a new one, the request once more
    //
    if ((status == 401) && (tP->oauthP != NULL) && (attempt == 0))
    {
      free(bP->buf);
      free(bP);
      tokenDrop(tP->oauthP, generation);
      continue;
    }

    if (status != 0)
      *bodyP = bP->buf;
    else
      free(bP->buf);

    free(bP);
    return status;
  }
}



// -----------------------------------------------------------------------------
//
// aasHttpError -
//
const char* aasHttpError(void)
{
  return (error[0] != 0) ? error : "no answer";
}



// -----------------------------------------------------------------------------
//
// aasHttpVersion -
//
const char* aasHttpVersion(void)
{
  return OpenSSL_version(OPENSSL_VERSION);
}
