#pragma once

#include "rakazo_types.h"

#include <string>

namespace rakazo {

std::string default_config_path();
std::string default_computer_root();
bool load_client_config(const std::string &path, ClientConfig &out_cfg);
bool save_client_config(const std::string &path, const ClientConfig &cfg, std::string &out_error);

}  // namespace rakazo
