// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QString>
#include <rhi/qrhi.h>

#include <cstdint>
#include <memory>

namespace AfterglowRender {

/// One readback of a graph's storage buffer. Qt keeps the address of the
/// result until a later frame completes it, also after the graph ends or its
/// PostChain goes. So the object lives on the heap, and its completion
/// callback holds it until Qt has written the result. The graph takes the
/// data only when it still has the generation that made the readback.
struct GraphReadback
{
    QRhiReadbackResult result;
    QString buffer;
    std::uint64_t generation = 0;
    bool done = false;

    /// Reads @p bytes from offset 0 of @p storage in @p updates. The caller
    /// keeps the result to collect it when done is set. When the caller drops
    /// it first, it lives on until the readback completes.
    static std::shared_ptr<GraphReadback> start(QRhiResourceUpdateBatch* updates, QRhiBuffer* storage, quint32 bytes,
                                                QString buffer, std::uint64_t generation)
    {
        auto readback = std::make_shared<GraphReadback>();
        readback->buffer = std::move(buffer);
        readback->generation = generation;
        // Qt calls a copy of the callback (finishActiveReadbacks() of the
        // Vulkan backend, for a buffer that is not Dynamic: a storage buffer
        // never is). So the object can drop its own copy here, and with it
        // the hold on itself: the copy keeps it until the call returns.
        readback->result.completed = [readback] {
            readback->done = true;
            readback->result.completed = nullptr;
        };
        updates->readBackBuffer(storage, 0, bytes, &readback->result);
        return readback;
    }
};

} // namespace AfterglowRender
