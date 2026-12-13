#include "ApResolve.h"

#include <initializer_list>  // for initializer_list
#include <map>               // for operator!=, operator==
#include <memory>            // for allocator, unique_ptr
#include <stdexcept>
#include <string_view>       // for string_view
#include <vector>            // for vector

#include "HTTPClient.h"  // for HTTPClient, HTTPClient::Response
#ifdef BELL_ONLY_CJSON
#include "cJSON.h"
#else
#include "nlohmann/json.hpp"      // for basic_json<>::object_t, basic_json
#include "nlohmann/json_fwd.hpp"  // for json
#endif

using namespace cspot;

ApResolve::ApResolve(std::string apOverride) {
  this->apOverride = apOverride;
}

std::string ApResolve::fetchFirstApAddress() {
  if (apOverride != "") {
    return apOverride;
  }

  auto request = bell::HTTPClient::get("https://apresolve.spotify.com/");
  if (!request || request->statusCode() != 200)
    throw std::runtime_error("Could not fetch Spotify access point list");
  if (request->hasContentLength() && request->contentLength() > 64 * 1024)
    throw std::runtime_error("Spotify access point response is too large");
  std::string_view responseStr = request->body();
  if (responseStr.empty() || responseStr.size() > 64 * 1024)
    throw std::runtime_error("Invalid Spotify access point response size");

#ifdef BELL_ONLY_CJSON
  auto deleter = [](cJSON* value) { cJSON_Delete(value); };
  std::unique_ptr<cJSON, decltype(deleter)> json(
      cJSON_ParseWithLength(responseStr.data(), responseStr.size()), deleter);
  cJSON* apList = json ? cJSON_GetObjectItemCaseSensitive(json.get(), "ap_list") : nullptr;
  cJSON* firstAp = cJSON_IsArray(apList) ? cJSON_GetArrayItem(apList, 0) : nullptr;
  if (!cJSON_IsString(firstAp) || !firstAp->valuestring || !firstAp->valuestring[0])
    throw std::runtime_error("Spotify returned no access points");
  return firstAp->valuestring;
#else
  auto json = nlohmann::json::parse(responseStr);
  if (!json.is_object() || !json.contains("ap_list") ||
      !json["ap_list"].is_array() || json["ap_list"].empty() ||
      !json["ap_list"][0].is_string() || json["ap_list"][0].get<std::string>().empty())
    throw std::runtime_error("Spotify returned no access points");
  return json["ap_list"][0].get<std::string>();
#endif
}
