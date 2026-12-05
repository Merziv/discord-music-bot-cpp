#pragma once

#include <string>
#include <vector>

struct HttpHeader
{
  std::string name;
  std::string value;
};

struct MediaStreamInput
{
  std::string url;
  std::vector<HttpHeader> httpHeaders;
  std::string formatId;
  std::string protocol;
};
