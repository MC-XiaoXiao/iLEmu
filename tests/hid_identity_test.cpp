// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "hid_event_transaction.hpp"

#include <stdexcept>
#include <string_view>

namespace {
using namespace ilemu;

void check(bool condition)
{
    if (!condition)
        throw std::runtime_error("unexpected HID contact or identity");
}

HidEventQueue::Event send(HidEventQueue& queue, TouchPhase phase, unsigned id)
{
    TouchInput touch { .phase = phase, .contact_id = id };
    check(queue.enqueue({ touch, 1U }));
    return queue.take(1, 0).value();
}

void sequential(HidEventQueue& queue)
{
    using enum DarwinGeneration;
    for (unsigned n = 1; n <= 300; ++n) {
        for (auto phase : { TouchPhase::Down, TouchPhase::Move, TouchPhase::Up }) {
            const auto event = send(queue, phase, 0);
            check(event.contacts.size() == 1);
            const auto& finger = event.contacts.front();
            check(finger.identity == n);
            for (auto abi : { Unknown, IphoneOs1, IphoneOs2, IphoneOs3,
                     Ios4, Ios5, Ios6 })
                check(HidEventTransaction::finger_identity(abi, finger) == 1);
            for (auto abi : { Ios7, Ios8, Ios9, Ios10 })
                check(HidEventTransaction::finger_identity(abi, finger) == n);
        }
    }
}

void concurrent(HidEventQueue& queue)
{
    send(queue, TouchPhase::Down, 42);
    send(queue, TouchPhase::Down, 7);
    send(queue, TouchPhase::Up, 42);
    // Hold slot 2 while slot 1 is reused across both identity boundaries.
    for (unsigned n = 3; n <= 300; ++n) {
        for (auto phase : { TouchPhase::Down, TouchPhase::Move, TouchPhase::Cancel }) {
            const auto event = send(queue, phase, 42);
            check(event.contacts.size() == 2);
            const auto& held = event.contacts[0];
            const auto& other = event.contacts[1];
            check(held.identity == 2 && other.identity == n);
            for (auto abi : { DarwinGeneration::Ios5, DarwinGeneration::Ios6 }) {
                check(HidEventTransaction::finger_identity(abi, held) == 2);
                check(HidEventTransaction::finger_identity(abi, other) == 1);
            }
        }
    }
    check(send(queue, TouchPhase::Up, 7).contacts.at(0).index == 2);
}
} // namespace

int main(int argc, char** argv)
{
    ilemu::HidEventQueue queue;
    queue.open({ 1, 0, 1 });
    if (argc == 2 && std::string_view(argv[1]) == "sequential")
        sequential(queue);
    else if (argc == 2 && std::string_view(argv[1]) == "concurrent")
        concurrent(queue);
    else
        return 1;
}
