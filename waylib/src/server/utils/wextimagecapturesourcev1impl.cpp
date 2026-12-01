// Copyright (C) 2025-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "wextimagecapturesourcev1impl.h"
#include <wpointer.h>
#include "wbufferrenderer_p.h"
#include "woutputrenderwindow.h"
#include "woutput.h"
#include "wqmlhelper_p.h"
#include "wrenderbufferblitter.h"
#include "wtools.h"
#include "wayliblogging.h"

#include <wlr_all.h>
#include <wcontainerof.h>

#include <QQuickItem>
#include <QQuickWindow>
#include <QSGNode>
#include <private/qquickitem_p.h>

extern "C" {
#include <pixman.h>
#include <drm_fourcc.h>
}

WAYLIB_SERVER_BEGIN_NAMESPACE

// The wlr_ext_image_capture_source_v1 has no data field and
// WExtImageCaptureSourceV1Impl is not standard-layout (QObject base), so a
// container_of lookup is not possible; use a registry instead.
static QHash<wlr_ext_image_capture_source_v1 *, WExtImageCaptureSourceV1Impl *> s_captureSourceMap;

struct DetachedNode {
    QSGNode *node;
    QSGNode *parent;
    QSGNode *nextSibling;
};

static void detachBackgroundBlitters(QQuickItem *item, QSGRootNode *captureRoot, QList<DetachedNode> &detached)
{
    for (auto *child : item->childItems()) {
        if (!qobject_cast<WRenderBufferBlitter *>(child)) {
            detachBackgroundBlitters(child, captureRoot, detached);
            continue;
        }

        auto *node = QQuickItemPrivate::get(child)->itemNodeInstance;
        for (auto *ancestor = node ? node->parent() : nullptr; ancestor; ancestor = ancestor->parent()) {
            if (ancestor == captureRoot) {
                detached.append(DetachedNode{node, node->parent(), node->nextSibling()});
                node->parent()->removeChildNode(node);
                break;
            }
        }
    }
}

const struct wlr_ext_image_capture_source_v1_interface WExtImageCaptureSourceV1Impl::impl = {
    .start = WExtImageCaptureSourceV1Impl::start,
    .stop = WExtImageCaptureSourceV1Impl::stop,
    .request_frame = WExtImageCaptureSourceV1Impl::request_frame,
    .copy_frame = WExtImageCaptureSourceV1Impl::copy_frame,
    .get_pointer_cursor = WExtImageCaptureSourceV1Impl::get_pointer_cursor,
};

WExtImageCaptureSourceV1Impl::WExtImageCaptureSourceV1Impl(QQuickItem *renderRoot, WOutput *output)
    : QObject(renderRoot)
    , m_renderRoot(renderRoot)
    , m_output(output)
    , m_resourceDestroy{{{}, handleResourceDestroy}, this}
{
    Q_ASSERT(m_renderRoot);
    Q_ASSERT(output);
    wl_list_init(&m_resourceDestroy.listener.link);
    connect(output, &WOutput::beforeDestroy, this, &WExtImageCaptureSourceV1Impl::handleOutputDestroy);

    // Initialize wlr_ext_image_capture_source_v1
    wlr_ext_image_capture_source_v1_init(&source, &impl);
    s_captureSourceMap.insert(&source, this);
}

bool WExtImageCaptureSourceV1Impl::accept(wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request *request)
{
    const auto *window = qobject_cast<WOutputRenderWindow *>(m_renderRoot->window());
    const qreal devicePixelRatio = window ? window->effectiveDevicePixelRatio() : 1.0;
    const QSize pixelSize = (m_renderRoot->size() * devicePixelRatio).toSize();
    const bool ready = window && configureSwapchain(pixelSize) && updateConstraints()
        && (source.shm_formats_len > 0 || source.dmabuf_formats.len > 0);
    m_swapchain.reset();

    if (!wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(request, ready ? &source : nullptr) || !ready)
        return false;

    auto *resource = wl_client_get_object(request->client, request->new_id);
    Q_ASSERT(resource);
    wl_resource_add_destroy_listener(resource, &m_resourceDestroy.listener);
    return true;
}

WExtImageCaptureSourceV1Impl::~WExtImageCaptureSourceV1Impl()
{
    m_output.clear();
    wl_list_remove(&m_resourceDestroy.listener.link);
    wl_list_init(&m_resourceDestroy.listener.link);
    releaseRendering();
    wlr_ext_image_capture_source_v1_finish(&source);
    s_captureSourceMap.remove(&source);
}

void WExtImageCaptureSourceV1Impl::handleResourceDestroy(wl_listener *listener, void *)
{
    auto *resource = W_CONTAINER_OF(listener, ResourceListener, listener);
    wl_list_remove(&listener->link);
    wl_list_init(&listener->link);
    // Existing sessions may outlive the source resource that created them.
    if (resource->owner->m_sessionCount == 0)
        resource->owner->deleteLater();
}

void WExtImageCaptureSourceV1Impl::handleOutputDestroy()
{
    m_output.clear();
    releaseRendering();
    deleteLater();
}

void WExtImageCaptureSourceV1Impl::start(struct wlr_ext_image_capture_source_v1 *source, bool with_cursors)
{
    auto *self = s_captureSourceMap.value(source);
    Q_ASSERT(self);
    self->start(with_cursors);
}

void WExtImageCaptureSourceV1Impl::start(bool with_cursors)
{
    if (++m_sessionCount != 1 || !m_output)
        return;

    // TODO: Implement cursor capture if needed
    qCDebug(lcWlImageCapture) << "WExtImageCaptureSourceV1Impl::start() with_cursors:" << with_cursors;

    // TODO: Optimize multiple clients capturing the same window
    // Currently each client creates its own WExtImageCaptureSourceV1Impl instance,
    // which means multiple render listeners for the same surface. Consider implementing
    // a manager to share render events among multiple capture sources.

    if (!m_renderRoot) {
        qCWarning(lcWlImageCapture) << "No render root available for capture";
        return;
    }

    m_renderWindow = qobject_cast<WOutputRenderWindow *>(m_renderRoot->window());
    if (!m_renderWindow) {
        qCWarning(lcWlImageCapture) << "No render window available for start";
        return;
    }

    if (!m_renderer) {
        m_renderer = new WBufferRenderer(m_renderWindow->contentItem());
        m_renderer->setCacheBuffer(false);
        m_renderer->setVisible(false);
        m_renderer->setOutput(m_output);
    }
    m_renderer->setSourceList({m_renderRoot.data()}, false);

    // Render offscreen while the scene graph frame is still open, the produced
    // buffer is exported later in handleRenderEnd().
    if (!m_frameConnection) {
        m_frameConnection = connect(m_renderWindow,
                                    &QQuickWindow::afterRendering,
                                    this,
                                    &WExtImageCaptureSourceV1Impl::renderFrame,
                                    Qt::DirectConnection);
        if (!m_frameConnection) {
            qCWarning(lcWlImageCapture) << "Cannot connect to after rendering of output render window";
        }
    }

    // Connect to renderEnd signal
    if (!m_renderEndConnection) {
        m_renderEndConnection = connect(m_renderWindow,
                                       &WOutputRenderWindow::renderEnd,
                                       this,
                                       &WExtImageCaptureSourceV1Impl::handleRenderEnd,
                                       Qt::AutoConnection);
        if (!m_renderEndConnection) {
            qCWarning(lcWlImageCapture) << "Cannot connect to render end of output render window";
        }
    }

    // Nothing is being rendered right now, make sure a frame comes.
    if (!m_renderWindow->inRendering() && m_output) {
        wlr_output_update_needs_frame(m_output->handle());
    }
}

void WExtImageCaptureSourceV1Impl::stop(struct wlr_ext_image_capture_source_v1 *source)
{
    auto *self = s_captureSourceMap.value(source);
    Q_ASSERT(self);
    Q_ASSERT(self->m_sessionCount > 0);
    if (--self->m_sessionCount == 0 && self->m_output) {
        self->releaseRendering();
        if (wl_list_empty(&self->m_resourceDestroy.listener.link))
            self->deleteLater();
    }
}

void WExtImageCaptureSourceV1Impl::releaseRendering()
{
    if (m_frameConnection) {
        disconnect(m_frameConnection);
        m_frameConnection = QMetaObject::Connection();
    }

    // Disconnect render end connection
    if (m_renderEndConnection) {
        disconnect(m_renderEndConnection);
        m_renderEndConnection = QMetaObject::Connection();
    }

    m_frameBuffer.reset();
    delete m_renderer.data();
    m_swapchain.reset();
}

void WExtImageCaptureSourceV1Impl::request_frame(struct wlr_ext_image_capture_source_v1 *source, bool schedule_frame)
{
    auto *self = s_captureSourceMap.value(source);
    Q_ASSERT(self);
    self->schedule_frame(schedule_frame);
}

void WExtImageCaptureSourceV1Impl::schedule_frame(bool schedule_frame)
{
    qCDebug(lcWlImageCapture) << "WExtImageCaptureSourceV1Impl::schedule_frame()";

    if (m_sessionCount == 0) {
        qCWarning(lcWlImageCapture) << "schedule_frame called but not capturing";
        return;
    }

    if (!m_renderRoot || !m_output) {
        qCWarning(lcWlImageCapture) << "No render root available for frame scheduling";
        return;
    }

    if (schedule_frame) {
        // Request output update to ensure next frame will be rendered
        wlr_output_update_needs_frame(m_output->handle());
    }

    qCDebug(lcWlImageCapture) << "Scheduled frame capture";
}

bool WExtImageCaptureSourceV1Impl::configureSwapchain(const QSize &pixelSize)
{
    if (m_swapchain && QSize(m_swapchain->width, m_swapchain->height) == pixelSize)
        return true;

    auto *renderer = m_output->renderer();
    auto *allocator = m_output->allocator();
    if (pixelSize.isEmpty() || !allocator || !renderer || !renderer->impl->get_render_formats)
        return false;

    const auto *formats = renderer->impl->get_render_formats(renderer);
    if (!formats)
        return false;

    const auto *format = wlr_drm_format_set_get(formats, DRM_FORMAT_ARGB8888);
    if (!format)
        format = wlr_drm_format_set_get(formats, DRM_FORMAT_XRGB8888);
    if (!format)
        return false;

    m_swapchain.reset(wlr_swapchain_create(allocator, pixelSize.width(), pixelSize.height(), format));
    return !!m_swapchain;
}

bool WExtImageCaptureSourceV1Impl::updateConstraints()
{
    if (!wlr_ext_image_capture_source_v1_set_constraints_from_swapchain(&source, m_swapchain.get(), m_output->renderer()))
        return false;

    m_constraintSize = QSize(m_swapchain->width, m_swapchain->height);
    return true;
}

void WExtImageCaptureSourceV1Impl::renderFrame()
{
    if (m_sessionCount == 0 || !m_renderer || !m_renderWindow || !m_renderRoot || !m_output)
        return;

    auto *rootNode = WQmlHelper::getRootNode(m_renderRoot);
    if (!rootNode)
        return;

    const qreal devicePixelRatio = m_renderWindow->effectiveDevicePixelRatio();
    const QSize pixelSize = (m_renderRoot->size() * devicePixelRatio).toSize();
    if (pixelSize.isEmpty())
        return;

    if (!configureSwapchain(pixelSize)) {
        qCWarning(lcWlImageCapture) << "Failed to configure capture swapchain:" << pixelSize;
        return;
    }

    WBufferUnlockPtr target(wlr_swapchain_acquire(m_swapchain.get()));
    if (!target)
        return;

    m_renderer->beginRender(target.get(),
                            devicePixelRatio,
                            WBufferRenderer::RedirectOpenGLContextDefaultFrameBufferObject,
                            WGlobal::ColorLoadPolicy::Clear);
    if (!m_renderer->currentBuffer()) {
        qCWarning(lcWlImageCapture) << "Failed to begin offscreen render";
        return;
    }

    // The output pass has already drawn these nodes. Keep its side of the
    // tree intact for the next pass by restoring them in reverse order.
    QList<DetachedNode> backgroundBlitters;
    detachBackgroundBlitters(m_renderRoot, rootNode, backgroundBlitters);

    // Dirty notifications walk up through both renderer roots. The capture
    // renderer consumes its flags now and the output renderer on its next draw.
    for (auto *node = rootNode->firstChild(); node; node = node->nextSibling())
        node->markDirty(QSGNode::DirtyForceUpdate);

    m_renderer->render(0, {});
    for (auto it = backgroundBlitters.crbegin(); it != backgroundBlitters.crend(); ++it) {
        if (it->nextSibling)
            it->parent->insertChildNodeBefore(it->node, it->nextSibling);
        else
            it->parent->appendChildNode(it->node);
    }
    m_renderer->endRender();

    m_frameBuffer.swap(target);
}

void WExtImageCaptureSourceV1Impl::handleRenderEnd()
{
    qCDebug(lcWlImageCapture) << "WExtImageCaptureSourceV1Impl::handleRenderEnd() - triggering frame event";

    if (m_sessionCount == 0) {
        qCWarning(lcWlImageCapture) << "handleRenderEnd called but not capturing";
        return;
    }

    if (!m_frameBuffer) {
        qCDebug(lcWlImageCapture) << "No rendered frame to export";
        return;
    }

    const QSize frameSize(m_frameBuffer->width, m_frameBuffer->height);
    if (frameSize != m_constraintSize && !updateConstraints()) {
        qCWarning(lcWlImageCapture) << "Failed to update capture constraints:" << frameSize;
        m_frameBuffer.reset();
        return;
    }

    WPixmanRegion fullDamage(0, 0, frameSize.width(), frameSize.height());

    // Create frame event and emit
    wlr_ext_image_capture_source_v1_frame_event event {
        .damage = fullDamage.get(),
    };
    wl_signal_emit_mutable(&source.events.frame, &event);
    m_frameBuffer.reset();

    qCDebug(lcWlImageCapture) << "Frame event emitted with damage region:" << frameSize;
}

void WExtImageCaptureSourceV1Impl::copy_frame(struct wlr_ext_image_capture_source_v1 *source,
                                              wlr_ext_image_copy_capture_frame_v1 *dst_frame,
                                              wlr_ext_image_capture_source_v1_frame_event *frame_event)
{
    auto *self = s_captureSourceMap.value(source);
    Q_ASSERT(self);
    self->copy_frame(dst_frame, frame_event);
}

void WExtImageCaptureSourceV1Impl::copy_frame(wlr_ext_image_copy_capture_frame_v1 *dst_frame,
                                              [[maybe_unused]] wlr_ext_image_capture_source_v1_frame_event *frame_event)
{
    qCDebug(lcWlImageCapture) << "WExtImageCaptureSourceV1Impl::copy_frame()";

    if (m_sessionCount == 0 || !m_output) {
        qCWarning(lcWlImageCapture) << "copy_frame called but not capturing";
        wlr_ext_image_copy_capture_frame_v1_fail(dst_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
        return;
    }

    auto *renderWindow = m_renderWindow.data();
    if (!renderWindow || !m_renderer) {
        qCWarning(lcWlImageCapture) << "No render window available";
        wlr_ext_image_copy_capture_frame_v1_fail(dst_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }

    wlr_buffer *src = m_frameBuffer.get();
    if (!src) {
        qCWarning(lcWlImageCapture) << "No internal buffer available, no frame rendered yet";
        wlr_ext_image_copy_capture_frame_v1_fail(dst_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }

    auto *renderer = renderWindow->renderer();
    if (!renderer) {
        qCWarning(lcWlImageCapture) << "No renderer available";
        wlr_ext_image_copy_capture_frame_v1_fail(dst_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }

    if (!dst_frame || !dst_frame->buffer) {
        qCWarning(lcWlImageCapture) << "Destination frame or buffer is null, cannot copy";
        if (dst_frame) {
            wlr_ext_image_copy_capture_frame_v1_fail(dst_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
        }
        return;
    }

    const QSize bufferSize(dst_frame->buffer->width, dst_frame->buffer->height);
    const QSize frameSize(src->width, src->height);
    if (bufferSize != frameSize) {
        qCDebug(lcWlImageCapture) << "Client buffer size" << bufferSize
                                 << "does not match capture frame size" << frameSize;
        wlr_ext_image_copy_capture_frame_v1_fail(dst_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
        return;
    }

    // Use wlroots image copy function with validated buffers
    bool success = wlr_ext_image_copy_capture_frame_v1_copy_buffer(dst_frame, src, renderer);
    qCDebug(lcWlImageCapture) << "Copy result:" << success;

    if (success) {
        // Successfully copied, mark frame as ready
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);

        wlr_ext_image_copy_capture_frame_v1_ready(dst_frame, WL_OUTPUT_TRANSFORM_NORMAL, &now);
        qCDebug(lcWlImageCapture) << "Frame copy successful";
    } else {
        qCWarning(lcWlImageCapture) << "Failed to copy frame buffer";
        wlr_ext_image_copy_capture_frame_v1_fail(dst_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
    }
}

wlr_ext_image_capture_source_v1_cursor *WExtImageCaptureSourceV1Impl::get_pointer_cursor(
    [[maybe_unused]] struct wlr_ext_image_capture_source_v1 *source, [[maybe_unused]] struct wlr_seat *seat)
{
    auto *self = s_captureSourceMap.value(source);
    Q_ASSERT(self);
    return self->get_pointer_cursor(seat);
}

wlr_ext_image_capture_source_v1_cursor *WExtImageCaptureSourceV1Impl::get_pointer_cursor([[maybe_unused]] wlr_seat *seat)
{
    qCDebug(lcWlImageCapture) << "WExtImageCaptureSourceV1Impl::get_pointer_cursor()";
    // TODO: Implement cursor retrieval logic
    // This needs to get cursor information from seat and create corresponding cursor structure
    // Currently return nullptr to indicate no cursor information
    return nullptr;
}

WAYLIB_SERVER_END_NAMESPACE
