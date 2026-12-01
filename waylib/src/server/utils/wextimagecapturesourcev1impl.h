// Copyright (C) 2025-2026 UnionTech Software Technology Co., Ltd.
// SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#pragma once

#include <wlr_fwd.h>
#include <wglobal.h>
#include <wpointer.h>
#include <wlr_all.h>

#include <QObject>
#include <QPointer>
#include <QSize>

QT_BEGIN_NAMESPACE
class QQuickItem;
QT_END_NAMESPACE

WAYLIB_SERVER_BEGIN_NAMESPACE

class WBufferRenderer;
class WOutput;
class WOutputRenderWindow;

class WAYLIB_SERVER_EXPORT WExtImageCaptureSourceV1Impl : public QObject
{
    Q_OBJECT
public:
    // renderRoot is the item subtree that gets rendered offscreen into the
    // source buffer.
    explicit WExtImageCaptureSourceV1Impl(QQuickItem *renderRoot, WOutput *output);
    ~WExtImageCaptureSourceV1Impl();

    bool accept(wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request *request);

private:
    static const struct wlr_ext_image_capture_source_v1_interface impl;
    void start(bool with_cursors);
    void releaseRendering();
    static void handleResourceDestroy(wl_listener *listener, void *data);
    void schedule_frame(bool schedule_frame);
    void copy_frame(wlr_ext_image_copy_capture_frame_v1 *dst_frame,
                    wlr_ext_image_capture_source_v1_frame_event *frame_event);
    wlr_ext_image_capture_source_v1_cursor *get_pointer_cursor(wlr_seat *seat);
    static void start(struct wlr_ext_image_capture_source_v1 *source, bool with_cursors);
    static void stop(struct wlr_ext_image_capture_source_v1 *source);
    static void request_frame(struct wlr_ext_image_capture_source_v1 *source, bool schedule_frame);
    static void copy_frame(struct wlr_ext_image_capture_source_v1 *source,
                           wlr_ext_image_copy_capture_frame_v1 *dst_frame,
                           wlr_ext_image_capture_source_v1_frame_event *frame_event);
    static wlr_ext_image_capture_source_v1_cursor *get_pointer_cursor(
        struct wlr_ext_image_capture_source_v1 *source, struct wlr_seat *seat);

private Q_SLOTS:
    void handleOutputDestroy();
    void renderFrame();
    void handleRenderEnd();

private:
    bool configureSwapchain(const QSize &pixelSize);
    bool updateConstraints();

    struct ResourceListener {
        wl_listener listener;
        WExtImageCaptureSourceV1Impl *owner;
    };

    wlr_ext_image_capture_source_v1 source;

    QPointer<QQuickItem> m_renderRoot;
    QPointer<WOutputRenderWindow> m_renderWindow;
    QPointer<WOutput> m_output;
    ResourceListener m_resourceDestroy;
    unsigned m_sessionCount = 0;
    QMetaObject::Connection m_renderEndConnection;
    QMetaObject::Connection m_frameConnection;

    // Offscreen renderer of m_renderRoot. Rendering happens in renderFrame(),
    // copy_frame() only copies the produced m_frameBuffer to the client.
    QPointer<WBufferRenderer> m_renderer;
    WUniquePointer<wlr_swapchain> m_swapchain;
    WBufferUnlockPtr m_frameBuffer;
    QSize m_constraintSize;
};

WAYLIB_SERVER_END_NAMESPACE
