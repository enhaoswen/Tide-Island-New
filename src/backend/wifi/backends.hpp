#pragma once

#include "backend/wifi/detail.hpp"

namespace Wifi::Nm {

/// @brief NetworkManager, org.freedesktop.NetworkManager.
extern const Detail::Backend k_backend;

}

namespace Wifi::Iwd {

/// @brief iwd, net.connman.iwd.
extern const Detail::Backend k_backend;

}
