/*
 * waffle_anisetted_store.inc -- Store SAP-200 Mescal (/v1/mescal-sign) and
 * Apple Configurator (/v1/configurator/{status,auth,acquire,erase}) engine
 * for waffle_anisetted.mm, adapted from tiann/iauth v0.9.0 +
 * iola1999/hackios-redmi-k90-iauth v0.7.0-k90.4 (GPL-3.0-or-later) on top of
 * OnePlus 12's multi-IPv4 TLS transport (https_apple_ipv4_ex).
 */

#define kWfStoreBagUrl \
    "https://init.itunes.apple.com/bag.xml?ix=6"
#define kWfSapCertFallback \
    "https://static.ips.apple.com/ipa_itunes/static/mtconstants/sign-sap-setup-cert.plist"
#define kWfSapSetupFallback \
    "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/signSapSetup"
#define kWfCfgUserAgent \
    "Configurator/2.17 (Macintosh; OS X 15.2; 24C101) AppleWebKit/0620.1.16.11.6"
#define kWfCfgClientApp "Configurator"
#define kWfCfgAuthFallback \
    "https://auth.itunes.apple.com/auth/v1/native/fast"
#define kWfCfgSapCertUrl \
    "https://static.ips.apple.com/ipa_itunes/static/mtconstants/sign-sap-setup-cert.plist"
#define kWfCfgSapSetupUrl \
    "https://buy.itunes.apple.com/WebObjects/MZPlay.woa/wa/signSapSetup"
#define kWfEntDownloadUrl \
    "https://p25-buy.itunes.apple.com/WebObjects/DownloadDispatch.woa/wa/ent/download"
#define kWfRedownloadUrl \
    "https://p25-buy.itunes.apple.com/WebObjects/DownloadDispatch.woa/wa/r/redownload"

struct WfConfiguratorSession {
	std::string dsid;
	std::string password_token;
	std::string pod;
	std::string storefront;
	std::string guid;
	std::map<std::string, std::string> cookies;

	bool valid(void) const {
		return !dsid.empty() && !password_token.empty() && !guid.empty();
	}
};

struct WfHttpsReply {
	long status = 0;
	NSData *body = nil;
	NSString *location = nil;
	NSString *storefront = nil;
	NSString *pod_hdr = nil;
	NSString *amd_action = nil;
	NSArray<NSString *> *set_cookies = nil;
};

static NSString *
wf_dict_hdr_ci(NSDictionary *d, NSString *key)
{
	if (![d isKindOfClass:[NSDictionary class]] || key == nil) return nil;
	for (id k in d) {
		if ([k isKindOfClass:[NSString class]] &&
		    [(NSString *)k caseInsensitiveCompare:key] == NSOrderedSame) {
			id v = d[k];
			return [v isKindOfClass:[NSString class]] ? (NSString *)v : nil;
		}
	}
	return nil;
}

static bool
wf_is_apple_store_host(NSString *host)
{
	if (![host isKindOfClass:[NSString class]] || host.length == 0) return false;
	NSString *low = host.lowercaseString;
	return [low hasSuffix:@".apple.com"] || [low hasSuffix:@".icloud.com"] ||
	       [low hasSuffix:@".icloud.com.cn"] || [low hasSuffix:@".mzstatic.com"] ||
	       [low hasSuffix:@".cdn-apple.com"] || [low hasSuffix:@".apple-cloudkit.com"];
}

static bool
wf_is_all_digits(const std::string &s)
{
	if (s.empty()) return false;
	for (char c : s) {
		if (c < '0' || c > '9') return false;
	}
	return true;
}

static std::string
wf_extract_pod_from_host(const std::string &host)
{
	if (host.size() < 4u || host[0] != 'p') return "";
	size_t dash = host.find('-');
	if (dash == std::string::npos || dash <= 1u || dash > 6u) return "";
	std::string digits = host.substr(1u, dash - 1u);
	return wf_is_all_digits(digits) ? digits : "";
}

static std::string
wf_plist_scalar_str(id v)
{
	if ([v isKindOfClass:[NSString class]]) {
		const char *s = [(NSString *)v UTF8String];
		return s ? std::string(s) : "";
	}
	if ([v isKindOfClass:[NSNumber class]]) {
		const char *s = [[(NSNumber *)v stringValue] UTF8String];
		return s ? std::string(s) : "";
	}
	return "";
}

static NSDictionary *
wf_parse_plist_dict(NSData *data)
{
	if (data == nil || data.length == 0) return nil;
	id obj = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:nil];
	return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
}

static NSData *
wf_encode_xml_plist(NSDictionary *dict)
{
	if (dict == nil) return nil;
	return [NSPropertyListSerialization dataWithPropertyList:dict
	                                                  format:NSPropertyListXMLFormat_v1_0
	                                                 options:0
	                                                   error:nil];
}

static NSData *
wf_extract_binary_field(NSDictionary *doc, NSString *key)
{
	if (![doc isKindOfClass:[NSDictionary class]] || key == nil) return nil;
	id v = doc[key];
	if ([v isKindOfClass:[NSData class]]) return (NSData *)v;
	if ([v isKindOfClass:[NSString class]]) {
		return [[NSData alloc] initWithBase64EncodedString:(NSString *)v
		                                           options:NSDataBase64DecodingIgnoreUnknownCharacters];
	}
	return nil;
}

static void
wf_merge_cookies_into_map(std::map<std::string, std::string> &cookies, NSArray<NSString *> *setCookies)
{
	for (id item in setCookies) {
		if (![item isKindOfClass:[NSString class]]) continue;
		const char *s = [(NSString *)item UTF8String];
		if (!s) continue;
		const char *semi = strchr(s, ';');
		std::string kv = semi ? std::string(s, (size_t)(semi - s)) : std::string(s);
		size_t eq = kv.find('=');
		if (eq == std::string::npos || eq == 0u) continue;
		std::string k = kv.substr(0u, eq);
		std::string v = kv.substr(eq + 1u);
		while (!k.empty() && (k.front() == ' ' || k.front() == '\t')) k.erase(k.begin());
		while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
		if (!k.empty()) cookies[k] = v;
	}
}

static std::string
wf_format_cookie_map(const std::map<std::string, std::string> &cookies)
{
	std::string out;
	for (const auto &kv : cookies) {
		if (!out.empty()) out += "; ";
		out += kv.first;
		out += '=';
		out += kv.second;
	}
	return out;
}

static std::string
wf_country_code_for_storefront(const std::string &sf)
{
	static const struct { const char *prefix; const char *cc; } kMap[] = {
		{ "143465", "cn" }, { "143441", "us" }, { "143462", "jp" },
		{ "143463", "hk" }, { "143470", "tw" }, { "143444", "gb" },
		{ "143455", "ca" }, { "143460", "au" }, { "143443", "de" },
		{ "143442", "fr" }, { "143466", "kr" }, { "143464", "sg" },
	};
	for (size_t i = 0u; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
		if (sf.rfind(kMap[i].prefix, 0) == 0) return kMap[i].cc;
	}
	return "us";
}

static WfHttpsReply
wf_apple_https_req(NSString *method, NSString *urlStr, NSDictionary *hdrs, NSData *body,
    bool followRedirects)
{
	WfHttpsReply out;
	NSString *cur = urlStr;
	for (int hop = 0; hop < (followRedirects ? 5 : 1); hop++) {
		long st = 0;
		NSDictionary *rh = nil;
		NSArray<NSString *> *sc = nil;
		NSData *data = https_apple_ipv4_ex(method, cur, hdrs, body, &st, &rh, &sc);
		out.status = st;
		out.body = data;
		out.location = wf_dict_hdr_ci(rh, @"Location");
		out.storefront = wf_dict_hdr_ci(rh, @"X-Set-Apple-Store-Front");
		if (!out.storefront.length) out.storefront = wf_dict_hdr_ci(rh, @"X-Apple-Store-Front");
		out.pod_hdr = wf_dict_hdr_ci(rh, @"pod");
		out.amd_action = wf_dict_hdr_ci(rh, @"X-Apple-AMD-Action");
		out.set_cookies = sc;
		if (!followRedirects || (st != 301 && st != 302 && st != 303 && st != 307 && st != 308) ||
		    !out.location.length) {
			break;
		}
		NSURL *baseU = [NSURL URLWithString:cur];
		NSURL *nextU = [NSURL URLWithString:out.location relativeToURL:baseU].absoluteURL;
		if (!nextU || !wf_is_apple_store_host(nextU.host)) break;
		cur = nextU.absoluteString;
		if (st == 303) {
			method = @"GET";
			body = nil;
		}
	}
	return out;
}

static std::string
wf_lookup_ios_external_version(uint64_t itemId, const std::string &cc)
{
	NSDictionary *hdrs = @{
		@"User-Agent": @kWfCfgUserAgent,
		@"Accept": @"application/json",
	};
	static const char *kPlatforms[3] = { "enterprisestore", "iphone", "ipad" };
	NSString *idKey = [NSString stringWithFormat:@"%llu", (unsigned long long)itemId];
	for (int i = 0; i < 3; i++) {
		NSString *url = [NSString stringWithFormat:
		    @"https://uclient-api.itunes.apple.com/WebObjects/MZStorePlatform.woa/wa/lookup"
		    "?version=2&id=%llu&p=mdm-lockup&caller=MDM&platform=%s&cc=%s&l=en",
		    (unsigned long long)itemId, kPlatforms[i], cc.c_str()];
		WfHttpsReply r = wf_apple_https_req(@"GET", url, hdrs, nil, true);
		if (r.status != 200 || r.body.length == 0) continue;
		id obj = [NSJSONSerialization JSONObjectWithData:r.body options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) continue;
		NSDictionary *results = [((NSDictionary *)obj)[@"results"] isKindOfClass:[NSDictionary class]]
		    ? ((NSDictionary *)obj)[@"results"] : nil;
		NSDictionary *entry = [results[idKey] isKindOfClass:[NSDictionary class]] ? results[idKey] : nil;
		NSArray *offers = [entry[@"offers"] isKindOfClass:[NSArray class]] ? entry[@"offers"] : nil;
		if (offers.count == 0 || ![offers[0] isKindOfClass:[NSDictionary class]]) continue;
		NSDictionary *ver = [offers[0][@"version"] isKindOfClass:[NSDictionary class]]
		    ? offers[0][@"version"] : nil;
		std::string extId = wf_plist_scalar_str(ver[@"externalId"]);
		if (!extId.empty() && extId != "0" && wf_is_all_digits(extId)) return extId;
	}
	return "";
}

static std::vector<uint64_t>
wf_lookup_bundle_items(uint64_t itemId, const std::string &cc)
{
	std::vector<uint64_t> items;
	NSString *url = [NSString stringWithFormat:@"https://apps.apple.com/%s/app-bundle/id%llu",
	    cc.c_str(), (unsigned long long)itemId];
	WfHttpsReply r = wf_apple_https_req(@"GET", url, @{
		@"User-Agent": @kWfCfgUserAgent,
		@"Accept": @"text/html",
	}, nil, true);
	if (r.status != 200 || r.body.length == 0) return items;
	NSData *head = [@"id=\"serialized-server-data\">" dataUsingEncoding:NSUTF8StringEncoding];
	NSData *tail = [@"</script>" dataUsingEncoding:NSUTF8StringEncoding];
	NSRange from = [r.body rangeOfData:head options:0 range:NSMakeRange(0, r.body.length)];
	if (from.location == NSNotFound) return items;
	NSUInteger start = NSMaxRange(from);
	NSRange to = [r.body rangeOfData:tail options:0 range:NSMakeRange(start, r.body.length - start)];
	if (to.location == NSNotFound) return items;
	id node = [NSJSONSerialization
	    JSONObjectWithData:[r.body subdataWithRange:NSMakeRange(start, to.location - start)]
	               options:0 error:nil];
	auto dict_at = [](id obj, NSString *key) -> id {
		return [obj isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)obj)[key] : nil;
	};
	node = dict_at(node, @"data");
	if (![node isKindOfClass:[NSArray class]] || [(NSArray *)node count] == 0) return items;
	node = ((NSArray *)node)[0];
	for (NSString *key in @[ @"data", @"shelfMapping", @"bundleChildren", @"items" ]) {
		node = dict_at(node, key);
	}
	if (![node isKindOfClass:[NSArray class]]) return items;
	for (id child in (NSArray *)node) {
		uint64_t cid = strtoull(wf_plist_scalar_str(dict_at(child, @"adamId")).c_str(), NULL, 10);
		if (cid != 0 && cid != itemId &&
		    std::find(items.begin(), items.end(), cid) == items.end()) {
			items.push_back(cid);
		}
	}
	return items;
}
