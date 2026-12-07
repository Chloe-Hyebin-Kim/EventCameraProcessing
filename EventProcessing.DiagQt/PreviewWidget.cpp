#include "PreviewWidget.h"

#include <QPainter>
#include <QResizeEvent>

#include <algorithm>
#include <cmath>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace
{
    // 프리뷰 최소 가로 크기(px). 세로는 카메라 비율에 맞춰 정해진다.
    constexpr int kMinPreviewWidth = 320;
}

PreviewWidget::PreviewWidget(QWidget* parent)
    : QWidget(parent)
    , m_aspect(16, 9)
{
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setAttribute(Qt::WA_OpaquePaintEvent); // 매번 전체를 직접 칠한다
    SetAspect(m_aspect);
}

void PreviewWidget::SetImage(const QPixmap& pixmap)
{
    m_pixmap = pixmap;
    update();
}

void PreviewWidget::Clear()
{
    m_pixmap = QPixmap();
    update();
}

void PreviewWidget::SetAspect(const QSize& sourceSize)
{
    if (sourceSize.width() <= 0 || sourceSize.height() <= 0)
    {
        return;
    }

    m_aspect = sourceSize;
    setMinimumSize(kMinPreviewWidth,
        std::max(1, kMinPreviewWidth * m_aspect.height() / m_aspect.width()));
    updateGeometry();
    update();
}

QSize PreviewWidget::FitAspect(const QSize& bounds) const
{
    return m_aspect.scaled(bounds, Qt::KeepAspectRatio);
}

QSize PreviewWidget::sizeHint() const
{
    // 레이아웃이 pixmap 크기에 끌려 커지지 않도록 고정된 값만 알려 준다(QLabel의 문제였음).
    return m_aspect.scaled(QSize(640, 640), Qt::KeepAspectRatio);
}

void PreviewWidget::paintEvent(QPaintEvent* /*event*/)
{
    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);

    if (m_pixmap.isNull())
    {
        return;
    }

    // 프레임 자체의 비율로 가운데 맞춤(카메라 비율과 같으면 위젯을 꽉 채운다).
    const QSize target = m_pixmap.size().scaled(size(), Qt::KeepAspectRatio);
    const QRect dst(QPoint((width() - target.width()) / 2, (height() - target.height()) / 2), target);

    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawPixmap(dst, m_pixmap);
}

void PreviewWidget::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    if (m_onResized)
    {
        m_onResized();
    }
}

bool PreviewWidget::ConstrainNativeSizing(void* message, const QSize& chromePx) const
{
#ifdef Q_OS_WIN
    const MSG* msg = static_cast<const MSG*>(message);
    if (msg == nullptr || msg->message != WM_SIZING || m_aspect.isEmpty())
    {
        return false;
    }

    RECT* r = reinterpret_cast<RECT*>(msg->lParam);
    const double aspect = static_cast<double>(m_aspect.width()) / m_aspect.height();
    const int previewW = (r->right - r->left) - chromePx.width();
    const int previewH = (r->bottom - r->top) - chromePx.height();
    const int heightFromWidth = static_cast<int>(std::lround(previewW / aspect)) + chromePx.height();
    const int widthFromHeight = static_cast<int>(std::lround(previewH * aspect)) + chromePx.width();

    switch (msg->wParam)
    {
    case WMSZ_LEFT:
    case WMSZ_RIGHT:
    case WMSZ_BOTTOMLEFT:
    case WMSZ_BOTTOMRIGHT:
        // 가로가 기준: 아래 변을 움직여 세로를 맞춘다.
        r->bottom = r->top + heightFromWidth;
        break;
    case WMSZ_TOPLEFT:
    case WMSZ_TOPRIGHT:
        // 가로가 기준: 위 변을 움직여 세로를 맞춘다(끌고 있는 모서리 쪽).
        r->top = r->bottom - heightFromWidth;
        break;
    case WMSZ_TOP:
    case WMSZ_BOTTOM:
        // 세로가 기준: 오른쪽 변을 움직여 가로를 맞춘다.
        r->right = r->left + widthFromHeight;
        break;
    default:
        return false;
    }
    return true;
#else
    (void)message;
    (void)chromePx;
    return false;
#endif
}
