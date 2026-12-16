/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
namespace ilemu {
struct DisplayFrame;
class GlesProgramTarget;
class EglProgramTarget {
public:
    virtual ~EglProgramTarget() = default;
    [[nodiscard]] virtual GlesProgramTarget& input() const = 0;
    // Queue the return dependency before touching the published image again.
    virtual void acquire() { }
    [[nodiscard]] virtual bool publish(DisplayFrame& frame) = 0;
    [[nodiscard]] virtual bool immutable_storage() const { return false; }
};
}
