#pragma once

#include <QPixmap>
#include <QSize>
#include <QWidget>

#include <functional>

// 카메라 프레임을 그리는 프리뷰 영역.
// 카메라 해상도의 가로세로 비율(SetAspect)을 알고 있어서, 위젯 크기와 상관없이 그 비율을 유지한 채
// 가운데에 맞춰 그린다(남는 부분은 검은색). 창 크기를 이 비율에 맞추는 일은 MainWindow가 한다
// (위젯 크기가 바뀔 때마다 SetResizedCallback으로 알려 준다).
class PreviewWidget : public QWidget
{
public:
    explicit PreviewWidget(QWidget* parent = nullptr);

    // 표시할 프레임. 다음 paintEvent에서 비율을 유지해 위젯 크기에 맞춰 그린다.
    void SetImage(const QPixmap& pixmap);
    void Clear();

    // 카메라 해상도(가로, 세로). 최소 크기도 이 비율에 맞춰 다시 정한다.
    void SetAspect(const QSize& sourceSize);
    QSize Aspect() const { return m_aspect; }

    // 주어진 크기 안에 들어가는, 카메라 비율을 지킨 가장 큰 크기.
    QSize FitAspect(const QSize& bounds) const;

    void SetResizedCallback(std::function<void()> callback) { m_onResized = std::move(callback); }

    QSize sizeHint() const override;

    // Windows 전용: 사용자가 창 테두리를 끄는 중(WM_SIZING)이면, 이 프리뷰가 카메라 비율을 유지하도록
    // 메시지의 창 사각형을 고친다. chromePx는 창 전체(테두리 포함)에서 프리뷰가 아닌 부분의 크기
    // (물리 픽셀). 처리했으면 true. 다른 플랫폼에서는 항상 false.
    bool ConstrainNativeSizing(void* message, const QSize& chromePx) const;

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    QPixmap m_pixmap;
    QSize m_aspect;
    std::function<void()> m_onResized;
};
