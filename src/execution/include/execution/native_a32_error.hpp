/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdexcept>

namespace ilemu::execution {

class NativeA32Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

}
