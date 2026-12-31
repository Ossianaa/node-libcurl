#include "bao_curl.h"

#define CHECK_CURLOK(e)                                          \
	{                                                            \
		CURLcode code = (e);                                     \
		this->m_lastCode = code;                                 \
		if (this->m_verbose && code != CURLcode::CURLE_OK)       \
		{                                                        \
			printf("CURL Error(%d):%s\n", __LINE__, curl_easy_strerror(code)); \
		}                                                        \
	}

#define CHECK_CURLSHOK(e)                                         \
	{                                                             \
		CURLSHcode code = (e);                                    \
		if (this->m_verbose && code != CURLSHE_OK)                \
		{                                                         \
			printf("CURL Error:%s\n", curl_share_strerror(code)); \
		}                                                         \
	}

NAMESPACE_BAO_START

static size_t read_func(char *dest, size_t size, size_t nmemb, void *userp)
{
  UploadBuffer_st *wt = (UploadBuffer_st *)userp;
  if (!wt) return 0;
  size_t buffer_max = size * nmemb;

  if(wt->sizeleft) {
    size_t copy_amt = wt->sizeleft;
    if(copy_amt > buffer_max)
      copy_amt = buffer_max;

    memcpy(dest, wt->readptr, copy_amt);
    wt->readptr += copy_amt;
    wt->sizeleft -= copy_amt;
    return copy_amt;
  }

  return 0;
}

// When an HTTP/2 stream is reset by the peer or the connection is
// interrupted and the request is retried, libcurl must rewind the request
// body to the start. Without seek support, a one-shot read callback cannot
// rewind, and curl fails with CURLE_SEND_FAIL_REWIND(65)
// "rewinding of the data stream failed".
static int seek_func(void *userp, curl_off_t offset, int whence)
{
  UploadBuffer_st *wt = (UploadBuffer_st *)userp;
  if (!wt || !wt->originptr)
    return CURL_SEEKFUNC_FAIL;

  curl_off_t origin_offset = 0;
  if (whence == SEEK_SET)
    origin_offset = offset;
  else if (whence == SEEK_CUR)
    origin_offset = (wt->readptr - wt->originptr) + offset;
  else if (whence == SEEK_END)
    origin_offset = (curl_off_t)wt->totalsize + offset;
  else
    return CURL_SEEKFUNC_CANTSEEK;

  if (origin_offset < 0 || (size_t)origin_offset > wt->totalsize)
    return CURL_SEEKFUNC_FAIL;

  wt->readptr = wt->originptr + origin_offset;
  wt->sizeleft = wt->totalsize - (size_t)origin_offset;
  return CURL_SEEKFUNC_OK;
}

size_t write_func(void *ptr, size_t size, size_t nmemb, std::string &stream)
{
    // This is where CURLE_WRITE_ERROR(23) "Failed writing received data"
    // originates. The whole response body accumulates in an in-memory string;
    // under memory pressure append() throws bad_alloc. An exception escaping
    // through libcurl's C stack is undefined behavior (crash or corruption),
    // so it must be caught here and return 0, letting curl cleanly report
    // CURLE_WRITE_ERROR. Appending directly avoids a temporary copy per chunk
    // and lowers allocation pressure.
    const size_t len = size * nmemb;
    try
    {
        stream.append(reinterpret_cast<const char *>(ptr), len);
        return len;
    }
    catch (const std::exception &)
    {
        return 0;
    }
    catch (...)
    {
        return 0;
    }
}

/* Chrome numbers its first QUIC Initial packet 1; ngtcp2 defaults to 0 and
   H3 fingerprint checkers report the value. */
static const long HTTP3_FP_INITIAL_PKT_NUM_CHROME = 1;

BaoCurl::BaoCurl()
{
    this->init();
}

BaoCurl::~BaoCurl()
{

    if (this->m_pHeaders)
    {
        curl_slist_free_all(this->m_pHeaders);
        this->m_pHeaders = NULL;
    }
    if (this->m_pConnectTo)
    {
        curl_slist_free_all(this->m_pConnectTo);
        this->m_pConnectTo = NULL;
    }
    if (this->m_pCURL) {
        curl_easy_cleanup(this->m_pCURL);
        this->m_pCURL = NULL;
    }
    if (this->m_pSHARE) {
        curl_share_cleanup(this->m_pSHARE);
        this->m_pSHARE = NULL;
    }
}

void BaoCurl::init()
{
    this->m_pCURL = curl_easy_init();
    this->m_pSHARE = curl_share_init();
    assert(this->m_pCURL);
    assert(this->m_pSHARE);
    CHECK_CURLSHOK(curl_share_setopt(this->m_pSHARE, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS));
    CHECK_CURLSHOK(curl_share_setopt(this->m_pSHARE, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION));
    CHECK_CURLSHOK(curl_share_setopt(this->m_pSHARE, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT));
    CHECK_CURLSHOK(curl_share_setopt(this->m_pSHARE, CURLSHOPT_SHARE, CURL_LOCK_DATA_PSL));
    CHECK_CURLSHOK(curl_share_setopt(this->m_pSHARE, CURLSHOPT_SHARE, CURL_LOCK_DATA_HSTS));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSL_VERIFYPEER, 0L));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSL_VERIFYHOST, 0L));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSL_CIPHER_LIST, "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:ECDHE-RSA-AES128-SHA:ECDHE-RSA-AES256-SHA:AES128-GCM-SHA256:AES256-GCM-SHA384:DH-RSA-AES128-GCM-SHA256:AES128-SHA:AES256-SHA"));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSL_EC_CURVES, "X25519:P-256:P-384"));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_ACCEPT_ENCODING, ""));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_COOKIEFILE, NULL));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_PRIVATE, this));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SHARE, this->m_pSHARE));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_UNRESTRICTED_AUTH, 1L));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_READFUNCTION, read_func));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SEEKFUNCTION, seek_func));
    std::string http3FpQuic = "dcid=8;scid=0;dgram=1250;pn_space=shared;ping=on";
    std::string http3FpSettings = "1:65536;6:262144;7:100;51:1;GREASE";
    std::string http3FpTransportParams = "12584:0x4f524947;9:103;1:30000;7:6291456;15:AUTO;4:15728640;GREASE;32:65536;3:1472;17:1@1,GREASE;8:100;6:6291456;5:6291456";
    std::string http3FpTls = "ciphers=1,2,3;alps=h3;grease=off";
    std::string tlsExtensionPermutationHttp3 = "0,15,19,23,9,1,14,21,17,4,7,27";
    std::string tlsVerifySigalgsHttp3 = "0x0403,0x0804,0x0401,0x0503,0x0805,0x0501,0x0806,0x0601,0x0201";
    std::string http3TrustAnchors = "";
    std::string http3FpH3 = "ctrl_grease=on;priority=u=0, i;qpack_streams=off;min_pkt_len=on;initial_pn_len2=on;coalesce=off;pmtud=off";
    setHttp3Fingerprint(
        http3FpQuic,
        http3FpSettings,
        http3FpTransportParams,
        http3FpTls,
        tlsExtensionPermutationHttp3,
        tlsVerifySigalgsHttp3,
        http3TrustAnchors,
        HTTP3_FP_INITIAL_PKT_NUM_CHROME,
        http3FpH3);
    setHttp2NextStreamId(1);
    this->setTimeout(15, 15);
}

void BaoCurl::open(std::string &method, std::string &url)
{
    std::transform(method.begin(), method.end(), method.begin(),
                   [](unsigned char c)
    {
        return std::toupper(c);
    });
    this->m_method = method;
    this->m_stream.header = "";
    this->m_stream.responseText = "";
    this->m_bProxy = false;
    this->m_bIsHttps = url.substr(0, 5) == "https";
    if (this->m_pHeaders)
    {
        curl_slist_free_all(this->m_pHeaders);
        this->m_pHeaders = NULL;
    }

    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_COOKIELIST, ""));

    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_URL, url.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_WRITEFUNCTION, &write_func));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_WRITEDATA, &this->m_stream.responseText));

    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HEADERFUNCTION, &write_func));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HEADERDATA, &this->m_stream.header));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_POST, method == "POST"));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_CUSTOMREQUEST, method.c_str()));
}

void BaoCurl::setRequestHeader(std::string &key, std::string &value)
{
    std::string _key = key;
    transform(_key.begin(), _key.end(), _key.begin(), ::tolower);
    if (_key == "user-agent")
    {
        CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_USERAGENT, value.c_str()));
    }
    // An empty value uses libcurl's "Header:" suppression syntax: the header
    // is not sent, and curl's internal defaults (such as the POST default
    // Content-Type: application/x-www-form-urlencoded) are suppressed as
    // well, matching browser behavior.
    if (value.empty())
    {
        this->m_pHeaders = curl_slist_append(this->m_pHeaders, (key + ":").c_str());
    }
    else
    {
        this->m_pHeaders = curl_slist_append(this->m_pHeaders, (key + ": " + value).c_str());
    }
}

void BaoCurl::setRequestHeader(std::string &keyValue)
{
    this->m_pHeaders = curl_slist_append(this->m_pHeaders, keyValue.c_str());
}

void BaoCurl::setRequestHeaders(std::string &header)
{
    auto lines = StringSplit(header, "\n");
    for (auto line : lines)
    {
        if (line.size() == 0)
        {
            continue;
        }
        // Split at the first ": " only; a value may itself contain ": "
        // (e.g. "Authorization: Bearer a:b") and must not be truncated.
        auto sep = line.find(": ");
        if (sep != std::string::npos)
        {
            std::string key = line.substr(0, sep);
            std::string value = line.substr(sep + 2);
            setRequestHeader(key, value);
        }
        else
        {
            setRequestHeader(line);
        }
    }
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTPHEADER, this->m_pHeaders));
}

void BaoCurl::setProxy(std::string &proxy)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_PROXY, proxy.c_str()));
    this->m_bProxy = true;
    this->m_bSocks = proxy.rfind("socks", 0) == 0;
    this->setConnState("proxy", proxy);
}

void BaoCurl::setProxy(std::string &proxy, std::string &username,
                       std::string &password)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_PROXY, proxy.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_PROXYUSERPWD, (username + ":" + password).c_str()));
    this->m_bProxy = true;
    this->m_bSocks = proxy.rfind("socks", 0) == 0;
    this->setConnState("proxy", proxy + "|" + username + ":" + password);
}

void BaoCurl::setConnState(const std::string &key, const std::string &value)
{
    // m_connState is an opaque "\x1fkey\x1evalue" record list, only ever
    // compared for equality between transfers or rewritten per key.
    std::string record = "\x1f" + key + "\x1e" + value;
    size_t pos = this->m_connState.find("\x1f" + key + "\x1e");
    if (pos == std::string::npos)
    {
        this->m_connState += record;
        return;
    }
    size_t end = this->m_connState.find('\x1f', pos + 1);
    if (end == std::string::npos)
    {
        this->m_connState.replace(pos, std::string::npos, record);
    }
    else
    {
        this->m_connState.replace(pos, end - pos, record);
    }
}

void BaoCurl::setConnectTo(std::string &connectTo)
{
    if (this->m_pConnectTo)
    {
        curl_slist_free_all(this->m_pConnectTo);
        this->m_pConnectTo = NULL;
    }
    auto arr = StringSplit(connectTo, "\n");
    for (auto arr_b = arr.begin(); arr_b != arr.end(); ++arr_b)
    {
        std::string arr_mem = *arr_b;
        if (arr_mem.size() == 0)
        {
            continue;
        }
        this->m_pConnectTo = curl_slist_append(this->m_pConnectTo, arr_mem.c_str());
    }
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_CONNECT_TO, this->m_pConnectTo));
    this->setConnState("connectto", connectTo);
}

void BaoCurl::setTimeout(
    int connectTime,
    int sendTime)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_CONNECTTIMEOUT, connectTime));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_TIMEOUT, sendTime));
}

void BaoCurl::sendByte(const char *data, const int len)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTPHEADER, this->m_pHeaders));
    if (this->m_bProxy && !this->m_bSocks)
    {
        if (this->m_bIsHttps)
        {
            CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTPPROXYTUNNEL, 1L));
        }
        else
        {
            CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_PROXYTYPE, CURLPROXY_HTTP));
        }
    }

    if (this->m_method == "POST" || this->m_method == "PUT" || this->m_method == "PATCH" || this->m_method == "DELETE")
    {

        m_postdata = std::make_unique<char[]>(len);
        if (len != 0)
        {
            memcpy((void *)m_postdata.get(), data, len);
        }
        this->wt = std::make_unique<UploadBuffer_st>();
        this->wt->readptr = (const char *)m_postdata.get();
        this->wt->originptr = (const char *)m_postdata.get();
        this->wt->sizeleft = len;
        this->wt->totalsize = len;
        CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_READDATA, this->wt.get()));
        CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SEEKDATA, this->wt.get()));
        // Resetting UPLOAD does not need to be done manually: in open() the
        // CURLOPT_POST 0/1 switch resets the internal httpreq to GET/POST.
        // Note that setting CURLOPT_UPLOAD=0 here explicitly would also flip
        // httpreq back to GET and override the POST state.
        if (this->m_method == "PUT" || this->m_method == "PATCH" || this->m_method == "DELETE")
        {
            CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_UPLOAD, 1L));
            CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_INFILESIZE_LARGE, (curl_off_t)this->wt->sizeleft));
        }
        else
        {
            CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)this->wt->sizeleft));
        }
    }
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_NOBODY, this->m_method == "HEAD" ? 1L : 0L));

    // A cached connection was negotiated under the options recorded in
    // m_sentConnState. If the current options differ (another JA3/HTTP2
    // fingerprint, proxy, connect-to, ...), reusing that connection would
    // make the peer see a TLS/HTTP2 profile that does not match this
    // request's options. CURLOPT_FRESH_CONNECT is consumed by the next
    // transfer and cleared again in onTransferFinished().
    if (this->m_connState != this->m_sentConnState)
    {
        CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_FRESH_CONNECT, 1L));
        this->m_sentConnState = this->m_connState;
    }
}

void BaoCurl::onTransferFinished()
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_FRESH_CONNECT, 0L));
}

void BaoCurl::setCookie(std::string &key, std::string &value, std::string &domain, std::string &path)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_COOKIELIST, StringFormat("Set-Cookie: %s=%s; Expires=Fri, 31 Dec 2077 23:59:59 GMT; domain=%s; Path=%s;", key.c_str(), value.c_str(), domain.c_str(), path.c_str()).c_str()));
}

void BaoCurl::deleteCookie(std::string &key, std::string &domain, std::string &path)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_COOKIELIST, StringFormat("Set-Cookie: %s=; Expires=Thu, 01 Jan 1970 00:00:00 GMT; domain=%s; Path=%s;", key.c_str(), domain.c_str(), path.c_str()).c_str()));
}

std::string BaoCurl::getCookies()
{
    struct curl_slist *cookies = NULL;
    std::string str;
    CHECK_CURLOK(curl_easy_getinfo(this->m_pCURL, CURLINFO_COOKIELIST, &cookies));
    struct curl_slist *cookiesOrign = cookies;

    if (!cookies)
    {
        return "";
    }
    do
    {
        str += cookies->data;
        str += "\n";
        cookies = cookies->next;
    } while (cookies);
    curl_slist_free_all(cookiesOrign);
    return str;
}

std::string BaoCurl::getCookie(std::string &key, std::string &domain, std::string &path)
{
    struct curl_slist *cookies = NULL;
    std::string str = "";
    CHECK_CURLOK(curl_easy_getinfo(this->m_pCURL, CURLINFO_COOKIELIST, &cookies));
    struct curl_slist *cookiesOrign = cookies;
    if (!cookies)
    {
        return "";
    }
    do
    {
        std::vector<std::string> vt = StringSplit(std::string(cookies->data), "\t");
        // A cookie line always carries 7 tab-separated fields
        // (domain, tailmatch, path, secure, expires, name, value); a
        // malformed line must be skipped, not crash via at().
        if (vt.size() < 7)
        {
            cookies = cookies->next;
            continue;
        }
        if (domain.size() != 0)
        {
            if (domain != vt.at(0) && (std::string("#HttpOnly_") + domain) != vt.at(0))
            {
                cookies = cookies->next;
                continue;
            }
        }
        if (path.size() != 0)
        {
            if (path != vt.at(2))
            {
                cookies = cookies->next;
                continue;
            }
        }
        if (vt.at(5) == key)
        {
            str = vt.at(6);
            break;
        }
        cookies = cookies->next;
    } while (cookies);
    curl_slist_free_all(cookiesOrign);
    return str;
}

long BaoCurl::getResponseStatus()
{
    long http_code;
    CHECK_CURLOK(curl_easy_getinfo(this->m_pCURL, CURLINFO_RESPONSE_CODE, &http_code));
    return http_code;
}

void BaoCurl::setSSLVerify(std::string &caPath)
{
    // An empty path leaves CURLOPT_CAINFO untouched, keeping libcurl's
    // compile-time default CA bundle; a non-empty path lets callers supply
    // their own CA (e.g. certifi).
    if (!caPath.empty())
    {
        CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_CAINFO, caPath.c_str()));
    }
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSL_VERIFYPEER, 1L));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSL_VERIFYHOST, 2L));
}

void BaoCurl::setTLSVerifySigalgs(std::string &sigalgs)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_TLS_VERIFY_SIGALGS, sigalgs.c_str()));
    this->setConnState("sigalgs", sigalgs);
}

void BaoCurl::setRedirect(bool enable)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_FOLLOWLOCATION, enable));
}

void BaoCurl::setVerbose(bool enable)
{
    this->m_verbose = enable;
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_VERBOSE, this->m_verbose ? 1L: 0L));
}

void BaoCurl::setHttpVersion(BaoCurl::HttpVersion version)
{
    int temp;
    switch (version)
    {
    case BaoCurl::HttpVersion::http1_1:
        temp = CURL_HTTP_VERSION_1_1;
        break;
    case BaoCurl::HttpVersion::http2:
        temp = CURL_HTTP_VERSION_2;
        break;
    case BaoCurl::HttpVersion::http3:
        temp = CURL_HTTP_VERSION_3;
        break;
    case BaoCurl::HttpVersion::http3_only:
        temp = CURL_HTTP_VERSION_3ONLY;
        break;
    default:
        printf("error httpVersion!\n");
        return;
    }
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP_VERSION, temp));
    this->setConnState("httpversion", std::to_string(temp));
}

unsigned int BaoCurl::getLastCurlCode()
{
    return this->m_lastCode;
}

const char *BaoCurl::getLastCurlCodeError()
{
    return curl_easy_strerror(this->m_lastCode);
}

std::string BaoCurl::getLastEffectiveUrl()
{
    char *effective_url = NULL;
    CHECK_CURLOK(curl_easy_getinfo(this->m_pCURL, CURLINFO_EFFECTIVE_URL, &effective_url));
    return effective_url ? std::string(effective_url) : std::string();
}

curl_off_t BaoCurl::getResponseContentLength()
{
    curl_off_t size;
    CHECK_CURLOK(curl_easy_getinfo(this->m_pCURL, CURLINFO_SIZE_DOWNLOAD_T, &size));
    return size;
}

curl_off_t BaoCurl::getResponseEncodedBodySize()
{
    curl_off_t size;
    CHECK_CURLOK(curl_easy_getinfo(this->m_pCURL, CURLINFO_SIZE_DOWNLOAD_T, &size));
    return size;
}

void BaoCurl::setInterface(std::string &network)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_INTERFACE, network.c_str()));
    this->setConnState("interface", network);
}

void BaoCurl::applyTrustAnchors(std::string &trust_anchors)
{
    // trust_anchors (0xCA34): an empty string clears the option (NULL),
    // restoring the libcurl built-in Chrome 152 default list; a non-empty
    // string overrides it with a name/hex list.
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_TRUST_ANCHORS,
                                  trust_anchors.empty() ? NULL : trust_anchors.c_str()));
}

void BaoCurl::setJA3Fingerprint(
    int tls_version, std::string &cipher, std::string &tls13_cipher, std::string &extensions, std::string &support_groups, int ec_point_formats, std::string &trust_anchors)
{

    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2 | CURL_SSLVERSION_MAX_TLSv1_3));

    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSL_CIPHER_LIST, cipher.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_TLS13_CIPHERS, tls13_cipher.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSL_EC_CURVES, support_groups.c_str()));
    // extensions unsupport
    // ec_point_formats unsupport
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_TLS_EXTENSION_PERMUTATION, extensions.c_str()));
    applyTrustAnchors(trust_anchors);
    this->setConnState("ja3", std::to_string(tls_version) + "|" + cipher + "|" + tls13_cipher + "|" + extensions + "|" + support_groups + "|" + std::to_string(ec_point_formats) + "|" + trust_anchors);
}

void BaoCurl::setAkamaiFingerprint(
    std::string& settings, int window_update, std::string &streams, std::string &pseudo_headers_order)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP2_SETTINGS, settings.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP2_WINDOW_UPDATE, window_update));
    if (streams != "0")
    {
        CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP2_STREAMS, streams.c_str()));
    }
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP2_PSEUDO_HEADERS_ORDER, pseudo_headers_order.c_str()));
    this->setConnState("akamai", settings + "|" + std::to_string(window_update) + "|" + streams + "|" + pseudo_headers_order);
}

void BaoCurl::setHttp3Fingerprint(
    std::string& quic,
    std::string& settings,
    std::string& transport_params,
    std::string& tls,
    std::string& tls_extension_permutation_http3,
    std::string& tls_verify_sigalgs_http3,
    std::string& trust_anchors,
    long initial_pkt_num,
    std::string& h3)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP3_FP_QUIC, quic.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP3_FP_SETTINGS, settings.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP3_FP_TRANSPORT_PARAMS, transport_params.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP3_FP_TLS, tls.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_TLS_EXTENSION_PERMUTATION_HTTP3, tls_extension_permutation_http3.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_TLS_VERIFY_SIGALGS_HTTP3, tls_verify_sigalgs_http3.c_str()));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP3_FP_INITIAL_PKT_NUM, initial_pkt_num));
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP3_FP_H3, h3.empty() ? NULL : h3.c_str()));
    applyTrustAnchors(trust_anchors);
    this->setConnState("http3", quic + "|" + settings + "|" + transport_params + "|" + tls + "|" + tls_extension_permutation_http3 + "|" + tls_verify_sigalgs_http3 + "|" + trust_anchors + "|" + std::to_string(initial_pkt_num) + "|" + h3);
}

void BaoCurl::setOnPublishCallback(BaoCurlOnPublishCallback callback)
{
    this->m_publishCallback = callback;
}

void BaoCurl::setHttp2NextStreamId(int stream_id)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_HTTP2_STREAM_ID, stream_id));
    this->setConnState("h2sid", std::to_string(stream_id));
}

void BaoCurl::setHttp2StreamWeight(int weight)
{
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_STREAM_WEIGHT, weight));
    this->setConnState("h2w", std::to_string(weight));
}

void BaoCurl::setSSLCert(void* sslCertBuffer, size_t sslCertBufferSize, void* sslPrivateKeyBuffer, size_t sslPrivateKeyBufferSize, std::string& type, std::string& password) {
    struct curl_blob sslCertBlob = { sslCertBuffer, sslCertBufferSize, CURL_BLOB_COPY };
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSLCERT_BLOB, &sslCertBlob));
    if (sslPrivateKeyBufferSize != 0) {
        struct curl_blob sslPrivateBlob = { sslPrivateKeyBuffer, sslPrivateKeyBufferSize, CURL_BLOB_COPY };
        CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSLKEY_BLOB, &sslPrivateBlob));
    }
    CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_SSLCERTTYPE, type.c_str()));
    if (password.size()) {
        CHECK_CURLOK(curl_easy_setopt(this->m_pCURL, CURLOPT_KEYPASSWD, password.c_str()));
    }
}

NAMESPACE_BAO_END
