/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdexcept>

namespace ilemu::execution {

class NativeA32Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

}
