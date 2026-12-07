#include "MainWindow.h"
#include "PreviewWidget.h"

#include "Utf8Path.h"
#include "Calibration/CalibrationImageBuilder.h"
#include "Calibration/CheckerboardDetector.h"
#include "Calibration/CalibrationIO.h"

#include <QAction>
#include <QActionGroup>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMap>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QScreen>
#include <QSlider>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <filesystem>

// CMakeLists.txt가 빌드 시점의 git 커밋 해시/날짜를 넣어 준다(EventProcessing.DiagQt/CMakeLists.txt
// 참고). 이 파일이 그 타깃 밖에서(예: 다른 빌드 스크립트로) 컴파일되는 경우를 대비한 기본값.
#ifndef EVENTCORE_GIT_COMMIT_HASH
#define EVENTCORE_GIT_COMMIT_HASH "unknown"
#endif
#ifndef EVENTCORE_BUILD_DATE
#define EVENTCORE_BUILD_DATE "unknown"
#endif

using namespace eventcore;
namespace fs = std::filesystem;

namespace
{
    QString FormatShotState(ShotState state)
    {
        switch (state)
        {
        case ShotState::Searching:  return QStringLiteral("SEARCHING");
        case ShotState::Ready:      return QStringLiteral("READY");
        case ShotState::Impact:     return QStringLiteral("IMPACT");
        case ShotState::Trajectory: return QStringLiteral("TRJCT");
        }
        return QStringLiteral("?");
    }

    // 슬라이더는 정수(int) 범위만 다루므로, 실제 마이크로초 타임스탬프 대신 [0, kSliderResolution]
    // 범위의 값으로 정규화해서 쓴다(긴 RAW 파일에서 타임스탬프가 int 범위를 넘는 것도 방지).
    constexpr int kSliderResolution = 10000;

    // 좌우 화살표 키 1회 입력당 이동하는 시간(1초).
    constexpr lli kArrowSeekStepUs = 1000000;

    // 프리뷰 페인트 최소 간격(ms). 워커는 windowUs(예: 10ms=100fps)마다 프레임을 올리지만,
    // 매 프레임 큰 픽스맵을 스케일링하면 UI가 못 따라가 이벤트 큐가 쌓여 시간이 갈수록 느려진다.
    // 화면 페인트를 ~30fps로 제한해 UI가 큐를 따라잡게 한다(프레임 처리 자체는 매 프레임 유지).
    constexpr qint64 kMinDrawIntervalMs = 33;

    // QString::toStdString()은 항상 UTF-8을 돌려주는데, Windows의 std::filesystem::path(const
    // std::string&) 생성자와 OpenCV의 cv::imwrite() 등은 그 바이트열을 UTF-8이 아니라 시스템
    // ANSI 코드페이지로 해석한다. 경로에 한글 등 비ASCII 문자가 있으면 실제로는 존재하지 않는
    // 엉뚱한 경로로 해석되어 파일을 못 찾거나 못 여는 원인이 된다. Utf8ToPath()
    // (EventProcessing.Core/Utf8Path.h - LiveEventStream::Start()가 RAW 파일을 열 때 쓰는 것과
    // 동일한 변환)로 UTF-8 -> UTF-16 -> path로 변환해 이 문제를 피한다(Linux에서는 경로를
    // 그대로 UTF-8 바이트로 다루므로 별다른 변환 없이 통과함).
    //
    // ToUtf8()은 RAW 파일 경로처럼 그대로 다른 API(LiveEventStream::Start)에 넘겨서 그쪽에서
    // 똑같이 Utf8ToPath()로 변환하게 할 문자열에 쓴다 - 여기서 먼저 native 인코딩으로 바꿔
    // 넘기면 그쪽의 Utf8ToPath()가 그 native 바이트를 UTF-8로 잘못 재해석해서 오히려 깨진다.
    std::string ToUtf8(const QString& path)
    {
        return path.toStdString();
    }

    std::filesystem::path ToNativePath(const QString& path)
    {
        return eventcore::Utf8ToPath(ToUtf8(path));
    }

    // IMX636의 알려진 표준 bias 6종 - 앱 시작 시부터 이 순서로 비활성화된 자리표시자 슬라이더를
    // 만들어 둔다(SeedBiasPlaceholders()). 실제 연결된 카메라가 이 중 일부만 보고하거나(펌웨어에
    // 따라 다를 수 있음) 이 목록에 없는 이름을 보고하면, 후자는 별도의 동적 행으로 추가된다.
    const QStringList& KnownBiasNames()
    {
        static const QStringList names = {
            QStringLiteral("bias_diff"),
            QStringLiteral("bias_diff_off"),
            QStringLiteral("bias_diff_on"),
            QStringLiteral("bias_fo"),
            QStringLiteral("bias_hpf"),
            QStringLiteral("bias_refr"),
        };
        return names;
    }

    struct BiasDescriptionPair
    {
        QString en;
        QString ko;
    };

    // 위 6종에 대한 영어/한국어 설명(값을 올렸을 때 어떻게 동작하는지 기준). LL_Bias_Info::get_description()이
    // 보고하는 HAL 원문의 번역이 아니라 이 프로젝트에서 직접 정리한 설명이다. 연결 전 자리표시자 툴팁으로도
    // 쓰이고, 연결 후에는 HAL이 실제 영어 설명을 보고하면 English 쪽만 그걸로 덮어쓴다(한국어는 이 표를 계속 씀).
    const QMap<QString, BiasDescriptionPair>& KnownBiasDescriptions()
    {
        static const QMap<QString, BiasDescriptionPair> table = {
            { QStringLiteral("bias_diff"), {
                QStringLiteral("Shifts the reference level for the ON/OFF thresholds."),
                QStringLiteral("ON/OFF 임계값의 기준 변경") } },
            { QStringLiteral("bias_diff_off"), {
                QStringLiteral("Higher values make it more sensitive to brightness decreases."),
                QStringLiteral("값 증가 시, 어두워지는 변화에 민감") } },
            { QStringLiteral("bias_diff_on"), {
                QStringLiteral("Higher values make it less sensitive to brightness increases."),
                QStringLiteral("값 증가 시, 밝아지는 변화에 둔감") } },
            { QStringLiteral("bias_fo"), {
                QStringLiteral("Higher values improve detection of fast brightness changes."),
                QStringLiteral("값 증가 시, 빠른 밝기 변화 감지 능력 증가") } },
            { QStringLiteral("bias_hpf"), {
                QStringLiteral("Higher values make it less sensitive to slow brightness changes."),
                QStringLiteral("값 증가 시, 느린 밝기 변화에 둔감") } },
            { QStringLiteral("bias_refr"), {
                QStringLiteral("Higher values let the same pixel fire events more often."),
                QStringLiteral("값 증가 시, 동일 픽셀에서 더 자주 이벤트 발생") } },
        };
        return table;
    }
}

MainWindow::MainWindow(QWidget* parent)
    : QWidget(parent)
{
    BuildUi();

    m_radioRaw->setChecked(true);
    m_editOutputDir->setText(QStringLiteral("./output"));
    m_editReadySec->setText(QStringLiteral("1.0"));
    m_editPreCaptureSec->setText(QStringLiteral("2.0"));
    m_editPostCaptureSec->setText(QStringLiteral("2.0"));
    m_editStablePx->setText(QStringLiteral("15"));
    m_editShotSpeed->setText(QStringLiteral("1000"));
    m_editDirConsistentFrames->setText(QStringLiteral("2"));
    m_editMaxDirDeviationDeg->setText(QStringLiteral("35"));
    m_editMissToleranceMs->setText(QStringLiteral("150"));
    m_editWindowUs->setText(QStringLiteral("10000"));
    // Calibration 누적 시간 초기 기본값 50 ms(실험용 시작값, 변경 가능). 하드코딩된 상수가 아니라
    // 이 입력 필드 값이 CalibrationImageBuilder로 전달된다.
    m_editAccumMs->setText(QStringLiteral("50"));
    // Checkerboard 기본값(내부 코너 9x5, 한 칸 35 mm). 실제 사용하는 보드에 맞게 GUI에서 변경.
    m_editCbCols->setText(QStringLiteral("9"));
    m_editCbRows->setText(QStringLiteral("5"));
    m_editCbSquareMm->setText(QStringLiteral("35"));

    // bias 기본값(연결 시 카메라에 적용됨). 사용자가 슬라이더로 바꾸면 이 값이 갱신되어,
    // 프로그램이 켜져 있는 동안 Start/Stop을 반복해도 마지막 값이 유지된다.
    m_savedBiasValues[QStringLiteral("bias_diff")] = -30;
    m_savedBiasValues[QStringLiteral("bias_diff_off")] = -15;
    m_savedBiasValues[QStringLiteral("bias_diff_on")] = -5;
    m_savedBiasValues[QStringLiteral("bias_fo")] = 20;

    UpdateRunButtons();
    m_labelState->setText(QStringLiteral("IDLE"));

    setWindowTitle(QStringLiteral("EventProcessing.DiagQt"));
    resize(960, 640);
    // 창이 화면에 뜬 뒤(크기가 확정된 뒤) 기본 카메라 해상도에 맞춰 키운다.
    QTimer::singleShot(0, this, &MainWindow::FitWindowToCamera);

    // RAW 파일이 끝까지 재생되면 LiveEventStream이 스스로 멈추는데(실시간 재생 스트림이라
    // 자연 종료를 UI에 알려줄 콜백이 없음), 그걸 놓치면 Start/Stop 버튼 상태가 계속
    // "재생 중"으로 남아 다음 Start 클릭이 씹히는 것처럼 보인다. 주기적으로 폴링해서 감지한다.
    m_pollTimer = new QTimer(this);
    connect(m_pollTimer, &QTimer::timeout, this, &MainWindow::onPollStreamState);
    m_pollTimer->start(200);
}

MainWindow::~MainWindow()
{
    // 소멸 시 워커 스레드가 이미 파괴 중인 this를 건드리지 않도록 먼저 확실히 멈춘다.
    m_stream.Stop();
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    // 녹화 중에 창을 닫으면 먼저 녹화를 마무리한다(RAW 파일을 정상적으로 닫기 위해).
    StopManualRecord();
    m_stream.Stop();
    QWidget::closeEvent(event);
}

bool MainWindow::nativeEvent(const QByteArray& eventType, void* message, NativeEventResult* result)
{
    if (m_preview != nullptr && m_preview->isVisible())
    {
        // 창 전체(테두리 포함)에서 프리뷰가 아닌 부분의 크기. WM_SIZING의 사각형은 물리 픽셀이다.
        const qreal dpr = devicePixelRatioF();
        const QSize chromePx(
            qRound(frameGeometry().width() * dpr) - qRound(m_preview->width() * dpr),
            qRound(frameGeometry().height() * dpr) - qRound(m_preview->height() * dpr));
        if (m_preview->ConstrainNativeSizing(message, chromePx))
        {
            *result = 1; // TRUE: 사각형을 고쳤음
            return true;
        }
    }
    return QWidget::nativeEvent(eventType, message, result);
}

void MainWindow::FitWindowToCamera()
{
    if (m_preview == nullptr || !isVisible() || isMaximized() || isFullScreen() || isMinimized())
    {
        return;
    }

    QScreen* scr = screen();
    if (scr == nullptr)
    {
        return;
    }

    // 프리뷰가 아닌 부분(컨트롤, 로그, 창 테두리)의 크기를 빼고 남는 화면 안에서,
    // 카메라 원본 해상도 이하의 가장 큰 크기로 프리뷰를 맞춘다.
    const QRect avail = scr->availableGeometry();
    const QSize frameChrome = frameGeometry().size() - m_preview->size();
    const QSize maxPreview(avail.width() - frameChrome.width(), avail.height() - frameChrome.height());

    QSize target = m_preview->Aspect();
    if (target.width() > maxPreview.width() || target.height() > maxPreview.height())
    {
        target = m_preview->FitAspect(maxPreview);
    }
    target = target.expandedTo(m_preview->minimumSize());

    resize(size() + (target - m_preview->size()));

    // 커진 창이 화면 밖으로 나가지 않게 옮긴다.
    const QRect fg = frameGeometry();
    const int x = std::max(avail.left(), std::min(fg.left(), avail.right() + 1 - fg.width()));
    const int y = std::max(avail.top(), std::min(fg.top(), avail.bottom() + 1 - fg.height()));
    if (x != fg.left() || y != fg.top())
    {
        move(x, y);
    }

    m_lastWindowSize = size();
}

void MainWindow::SchedulePreviewAspectFix()
{
    // 레이아웃이 크기를 바꾸는 도중에 창 크기를 다시 바꾸지 않도록, 이벤트 루프로 미룬다.
    if (m_previewAspectFixPending)
    {
        return;
    }
    m_previewAspectFixPending = true;
    QTimer::singleShot(0, this, &MainWindow::FixPreviewAspect);
}

void MainWindow::FixPreviewAspect()
{
    m_previewAspectFixPending = false;

    // 최대화/전체화면에서는 창 크기를 바꿀 수 없으므로 검은 여백으로 비율만 지킨다.
    if (m_preview == nullptr || !isVisible() || isMaximized() || isFullScreen() || isMinimized())
    {
        m_lastWindowSize = size();
        return;
    }

    const QSize pv = m_preview->size();
    const QSize aspect = m_preview->Aspect();
    const QSize changed = size() - m_lastWindowSize;

    // 사용자가 세로만(또는 세로를 더 많이) 바꿨으면 세로 기준, 아니면 가로 기준으로 맞춘다.
    // 창 크기는 그대로인데 프리뷰만 바뀐 경우(캘리브레이션 패널 표시 등)는 가로 기준.
    QSize target;
    if (std::abs(changed.height()) > std::abs(changed.width()))
    {
        target = QSize(qRound(pv.height() * static_cast<double>(aspect.width()) / aspect.height()), pv.height());
    }
    else
    {
        target = QSize(pv.width(), qRound(pv.width() * static_cast<double>(aspect.height()) / aspect.width()));
    }

    const QSize delta = target - pv;
    // DPI 반올림 오차 정도는 무시한다(드래그 중 미세하게 흔들리지 않도록).
    if (std::abs(delta.width()) > 2 || std::abs(delta.height()) > 2)
    {
        resize(size() + delta);
    }

    m_lastWindowSize = size();
}

void MainWindow::keyPressEvent(QKeyEvent* event)
{
    if (m_running && m_seekRangeKnown && (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right))
    {
        const lli currentUs = SliderValueToTimestamp(m_sliderPosition->value());
        const lli targetUs = (event->key() == Qt::Key_Left)
            ? (currentUs - kArrowSeekStepUs)
            : (currentUs + kArrowSeekStepUs);

        SeekTo(targetUs);
        event->accept();
        return;
    }

    QWidget::keyPressEvent(event);
}

void MainWindow::BuildUi()
{
    auto* root = new QVBoxLayout(this);

    // --- Menu bar: File - Settings - About ---
    // QWidget(비 QMainWindow)에도 QLayout::setMenuBar()로 메뉴바를 얹을 수 있다.
    auto* menuBar = new QMenuBar(this);

    // File: Source 그룹의 라디오/찾아보기 버튼과 똑같은 동작을 메뉴에서도 쓸 수 있게 한다
    // (버튼 자체는 그대로 남겨 둠 - 메뉴는 추가 경로일 뿐, 대체가 아님).
    m_menuFile = menuBar->addMenu(QString());
    m_menuMode = m_menuFile->addMenu(QString());

    m_actionModeLive = m_menuMode->addAction(QString());
    m_actionModeRaw = m_menuMode->addAction(QString());
    m_actionModeLive->setCheckable(true);
    m_actionModeRaw->setCheckable(true);

    auto* modeGroup = new QActionGroup(this);
    modeGroup->addAction(m_actionModeLive);
    modeGroup->addAction(m_actionModeRaw);

    m_menuFile->addSeparator();
    m_actionOpenFile = m_menuFile->addAction(QString());
    m_actionSetOutputPath = m_menuFile->addAction(QString());

    // Settings: English/Korean.
    m_menuSettings = menuBar->addMenu(QString());
    m_menuLanguage = m_menuSettings->addMenu(QString());

    m_actionLangEnglish = m_menuLanguage->addAction(QStringLiteral("English"));
    m_actionLangKorean = m_menuLanguage->addAction(QStringLiteral("한국어"));
    m_actionLangEnglish->setCheckable(true);
    m_actionLangKorean->setCheckable(true);
    m_actionLangKorean->setChecked(true);

    auto* langGroup = new QActionGroup(this);
    langGroup->addAction(m_actionLangEnglish);
    langGroup->addAction(m_actionLangKorean);

    connect(m_actionLangEnglish, &QAction::triggered, this, [this]() { SetLanguage(AppLanguage::English); });
    connect(m_actionLangKorean, &QAction::triggered, this, [this]() { SetLanguage(AppLanguage::Korean); });

    // About: Version / License.
    m_menuAbout = menuBar->addMenu(QString());
    m_actionAboutVersion = m_menuAbout->addAction(QString());
    m_actionAboutLicense = m_menuAbout->addAction(QString());

    connect(m_actionAboutVersion, &QAction::triggered, this, &MainWindow::onShowAboutVersion);
    connect(m_actionAboutLicense, &QAction::triggered, this, &MainWindow::onShowAboutLicense);

    root->setMenuBar(menuBar);

    // --- Source ---
    m_boxSource = new QGroupBox(this);
    auto* sourceLayout = new QGridLayout(m_boxSource);

    m_radioLive = new QRadioButton(m_boxSource);
    m_radioRaw = new QRadioButton(m_boxSource);
    m_editRawPath = new QLineEdit(m_boxSource);
    m_btnBrowseRaw = new QPushButton(m_boxSource);

    sourceLayout->addWidget(m_radioLive, 0, 0);
    sourceLayout->addWidget(m_radioRaw, 0, 1);
    sourceLayout->addWidget(m_editRawPath, 1, 0, 1, 2);
    sourceLayout->addWidget(m_btnBrowseRaw, 1, 2);

    root->addWidget(m_boxSource);

    // --- Output ---
    m_boxOutput = new QGroupBox(this);
    auto* outputLayout = new QHBoxLayout(m_boxOutput);

    m_editOutputDir = new QLineEdit(m_boxOutput);
    m_btnBrowseOutput = new QPushButton(m_boxOutput);

    outputLayout->addWidget(m_editOutputDir);
    outputLayout->addWidget(m_btnBrowseOutput);

    root->addWidget(m_boxOutput);

    // --- Shot trigger params ---
    m_boxShotTrigger = new QGroupBox(this);
    auto* paramLayout = new QGridLayout(m_boxShotTrigger);

    m_editReadySec = new QLineEdit(m_boxShotTrigger);
    m_editPreCaptureSec = new QLineEdit(m_boxShotTrigger);
    m_editPostCaptureSec = new QLineEdit(m_boxShotTrigger);
    m_editStablePx = new QLineEdit(m_boxShotTrigger);
    m_editShotSpeed = new QLineEdit(m_boxShotTrigger);
    m_editDirConsistentFrames = new QLineEdit(m_boxShotTrigger);
    m_editMaxDirDeviationDeg = new QLineEdit(m_boxShotTrigger);
    m_editMissToleranceMs = new QLineEdit(m_boxShotTrigger);
    m_editWindowUs = new QLineEdit(m_boxShotTrigger);

    m_labelReadySec = new QLabel(m_boxShotTrigger);
    m_labelPreCaptureSec = new QLabel(m_boxShotTrigger);
    m_labelPostCaptureSec = new QLabel(m_boxShotTrigger);
    m_labelStablePx = new QLabel(m_boxShotTrigger);
    m_labelShotSpeed = new QLabel(m_boxShotTrigger);
    m_labelDirConsistentFrames = new QLabel(m_boxShotTrigger);
    m_labelMaxDirDeviationDeg = new QLabel(m_boxShotTrigger);
    m_labelMissToleranceMs = new QLabel(m_boxShotTrigger);
    m_labelWindowUs = new QLabel(m_boxShotTrigger);

    paramLayout->addWidget(m_labelReadySec, 0, 0);
    paramLayout->addWidget(m_editReadySec, 0, 1);
    paramLayout->addWidget(m_labelPreCaptureSec, 0, 2);
    paramLayout->addWidget(m_editPreCaptureSec, 0, 3);
    paramLayout->addWidget(m_labelPostCaptureSec, 0, 4);
    paramLayout->addWidget(m_editPostCaptureSec, 0, 5);
    paramLayout->addWidget(m_labelStablePx, 1, 0);
    paramLayout->addWidget(m_editStablePx, 1, 1);
    paramLayout->addWidget(m_labelShotSpeed, 1, 2);
    paramLayout->addWidget(m_editShotSpeed, 1, 3);
    paramLayout->addWidget(m_labelDirConsistentFrames, 1, 4);
    paramLayout->addWidget(m_editDirConsistentFrames, 1, 5);
    paramLayout->addWidget(m_labelMaxDirDeviationDeg, 2, 0);
    paramLayout->addWidget(m_editMaxDirDeviationDeg, 2, 1);
    paramLayout->addWidget(m_labelMissToleranceMs, 2, 2);
    paramLayout->addWidget(m_editMissToleranceMs, 2, 3);
    paramLayout->addWidget(m_labelWindowUs, 2, 4);
    paramLayout->addWidget(m_editWindowUs, 2, 5);

    root->addWidget(m_boxShotTrigger);

    // --- Calibration (Phase 1: 모드 토글 + 누적 시간 + 상태) ---
    // Calibration Mode가 켜지면 원본 event를 Δt(누적 시간)만큼 모아 polarity 기반 calibration
    // 이미지를 만들어 프리뷰에 표시한다. 이 모드에서는 ShotTrigger/BallDetector 경로를 건너뛰므로,
    // 기존 샷 감지/녹화 동작에 영향을 주지 않는다.
    m_boxCalibration = new QGroupBox(this);
    auto* calibOuterLayout = new QVBoxLayout(m_boxCalibration);

    // 1행: [Calibration Mode] [Accumulation(ms)] ... [상태(Detected)]
    m_checkCalibMode = new QCheckBox(m_boxCalibration);
    m_labelAccumMs = new QLabel(m_boxCalibration);
    m_editAccumMs = new QLineEdit(m_boxCalibration);
    m_editAccumMs->setMaximumWidth(80);
    m_labelCalibStatus = new QLabel(m_boxCalibration);

    auto* calibRow1 = new QHBoxLayout();
    calibRow1->addWidget(m_checkCalibMode);
    calibRow1->addSpacing(16);
    calibRow1->addWidget(m_labelAccumMs);
    calibRow1->addWidget(m_editAccumMs);
    calibRow1->addStretch();
    calibRow1->addWidget(m_labelCalibStatus);
    calibOuterLayout->addLayout(calibRow1);

    // 2행: Checkerboard [Rows][ ] [Columns][ ] [Square(mm)][ ]
    m_labelCheckerboard = new QLabel(m_boxCalibration);
    m_labelCbRows = new QLabel(m_boxCalibration);
    m_editCbRows = new QLineEdit(m_boxCalibration);
    m_editCbRows->setMaximumWidth(60);
    m_labelCbCols = new QLabel(m_boxCalibration);
    m_editCbCols = new QLineEdit(m_boxCalibration);
    m_editCbCols->setMaximumWidth(60);
    m_labelCbSquareMm = new QLabel(m_boxCalibration);
    m_editCbSquareMm = new QLineEdit(m_boxCalibration);
    m_editCbSquareMm->setMaximumWidth(70);

    auto* calibRow2 = new QHBoxLayout();
    calibRow2->addWidget(m_labelCheckerboard);
    calibRow2->addSpacing(8);
    calibRow2->addWidget(m_labelCbRows);
    calibRow2->addWidget(m_editCbRows);
    calibRow2->addSpacing(8);
    calibRow2->addWidget(m_labelCbCols);
    calibRow2->addWidget(m_editCbCols);
    calibRow2->addSpacing(8);
    calibRow2->addWidget(m_labelCbSquareMm);
    calibRow2->addWidget(m_editCbSquareMm);
    calibRow2->addStretch();
    calibOuterLayout->addLayout(calibRow2);

    // 3행: [Capture Sample] [Remove Last] [Clear] ... [Samples: N]
    m_btnCaptureSample = new QPushButton(m_boxCalibration);
    m_btnRemoveLastSample = new QPushButton(m_boxCalibration);
    m_btnClearSamples = new QPushButton(m_boxCalibration);
    m_btnRunCalibration = new QPushButton(m_boxCalibration);
    m_labelSamples = new QLabel(m_boxCalibration);

    auto* calibRow3 = new QHBoxLayout();
    calibRow3->addWidget(m_btnCaptureSample);
    calibRow3->addWidget(m_btnRemoveLastSample);
    calibRow3->addWidget(m_btnClearSamples);
    calibRow3->addWidget(m_btnRunCalibration);
    calibRow3->addStretch();
    calibRow3->addWidget(m_labelSamples);
    calibOuterLayout->addLayout(calibRow3);

    // 4행: [Save Calibration] [Load Calibration]
    m_btnSaveCalibration = new QPushButton(m_boxCalibration);
    m_btnLoadCalibration = new QPushButton(m_boxCalibration);

    auto* calibRow4 = new QHBoxLayout();
    calibRow4->addWidget(m_btnSaveCalibration);
    calibRow4->addWidget(m_btnLoadCalibration);
    calibRow4->addStretch();
    calibOuterLayout->addLayout(calibRow4);

    root->addWidget(m_boxCalibration);

    connect(m_btnCaptureSample, &QPushButton::clicked, this, &MainWindow::onCaptureSampleClicked);
    connect(m_btnRemoveLastSample, &QPushButton::clicked, this, &MainWindow::onRemoveLastSampleClicked);
    connect(m_btnClearSamples, &QPushButton::clicked, this, &MainWindow::onClearSamplesClicked);
    connect(m_btnRunCalibration, &QPushButton::clicked, this, &MainWindow::onRunCalibrationClicked);
    connect(m_btnSaveCalibration, &QPushButton::clicked, this, &MainWindow::onSaveCalibrationClicked);
    connect(m_btnLoadCalibration, &QPushButton::clicked, this, &MainWindow::onLoadCalibrationClicked);

    connect(m_checkCalibMode, &QCheckBox::toggled, this, &MainWindow::onCalibrationModeToggled);
    // 누적 시간이 바뀌면 snapshot을 갱신하고, 실행 중 + calibration 모드면 빌더를 새 Δt로 다시 만든다.
    connect(m_editAccumMs, &QLineEdit::editingFinished, this, [this]()
    {
        SnapshotCalibConfigFromUi();
        if (m_calibrationMode.load() && m_runState != RunState::Idle)
        {
            std::lock_guard<std::mutex> lock(m_procMutex);
            RebuildCalibBuilderLocked();
        }
    });
    // Checkerboard 설정(rows/cols/square)이 바뀌면 워커가 읽는 snapshot을 갱신한다(다음 프레임부터 반영).
    const auto snapshotCb = [this]() { SnapshotCalibConfigFromUi(); };
    connect(m_editCbRows, &QLineEdit::editingFinished, this, snapshotCb);
    connect(m_editCbCols, &QLineEdit::editingFinished, this, snapshotCb);
    connect(m_editCbSquareMm, &QLineEdit::editingFinished, this, snapshotCb);

    // --- Camera bias (Live camera only; populated after a successful Start()) ---
    m_boxBias = new QGroupBox(this);
    auto* biasOuterLayout = new QVBoxLayout(m_boxBias);

    // 상단 헤더 행: [연결 상태 라벨] .... [Save Bias...] [Load Bias...] 를 한 줄에 둔다.
    // (저장/불러오기 버튼은 연결 중일 때만 활성화)
    m_labelBiasUnavailable = new QLabel(m_boxBias);
    m_btnSaveBias = new QPushButton(m_boxBias);
    m_btnLoadBias = new QPushButton(m_boxBias);
    m_btnSaveBias->setEnabled(false);
    m_btnLoadBias->setEnabled(false);

    auto* biasHeaderLayout = new QHBoxLayout();
    biasHeaderLayout->addWidget(m_labelBiasUnavailable);
    biasHeaderLayout->addStretch();
    biasHeaderLayout->addWidget(m_btnSaveBias);
    biasHeaderLayout->addWidget(m_btnLoadBias);
    biasOuterLayout->addLayout(biasHeaderLayout);

    connect(m_btnSaveBias, &QPushButton::clicked, this, &MainWindow::onSaveBiasClicked);
    connect(m_btnLoadBias, &QPushButton::clicked, this, &MainWindow::onLoadBiasClicked);

    // 2열 배치: 왼쪽 열(bias_diff/off/on)과 오른쪽 열(bias_fo/hpf/refr)을 나란히 둔다.
    auto* biasColumnsLayout = new QHBoxLayout();
    m_biasFormLeft = new QFormLayout();
    m_biasFormRight = new QFormLayout();
    biasColumnsLayout->addLayout(m_biasFormLeft, 1);
    biasColumnsLayout->addSpacing(24);
    biasColumnsLayout->addLayout(m_biasFormRight, 1);
    biasOuterLayout->addLayout(biasColumnsLayout);

    root->addWidget(m_boxBias);

    // 연결 전에도 IMX636의 표준 bias 6종을 비활성화된 자리표시자 슬라이더로 바로 보여준다
    // (Live camera가 실제로 연결되면 PopulateBiasControls()가 실제 값으로 채우고 활성화함).
    SeedBiasPlaceholders();

    // --- Controls ---
    auto* controlLayout = new QHBoxLayout();
    m_btnStartStop = new QPushButton(this);
    m_btnPauseResume = new QPushButton(this);
    m_btnRecordSave = new QPushButton(this);
    // 항목 텍스트는 RetranslateUi에서 채운다(인덱스 0 = PNG 프레임, 1 = RAW).
    m_comboRecordFormat = new QComboBox(this);
    m_comboRecordFormat->addItem(QString());
    m_comboRecordFormat->addItem(QString());
    m_labelStateCaption = new QLabel(this);
    m_labelState = new QLabel(QStringLiteral("IDLE"), this);
    m_labelState->setStyleSheet(QStringLiteral("font-weight: bold;"));

    controlLayout->addWidget(m_btnStartStop);
    controlLayout->addWidget(m_btnPauseResume);
    controlLayout->addWidget(m_btnRecordSave);
    controlLayout->addWidget(m_comboRecordFormat);
    controlLayout->addStretch();
    controlLayout->addWidget(m_labelStateCaption);
    controlLayout->addWidget(m_labelState);

    root->addLayout(controlLayout);

    // --- Seek (RAW playback only; disabled/reset while stopped or on a live camera) ---
    auto* seekLayout = new QHBoxLayout();
    m_sliderPosition = new QSlider(Qt::Horizontal, this);
    m_sliderPosition->setRange(0, kSliderResolution);
    m_sliderPosition->setEnabled(false);
    m_labelTime = new QLabel(QStringLiteral("--:--.- / --:--.-"), this);

    seekLayout->addWidget(m_sliderPosition, 1);
    seekLayout->addWidget(m_labelTime);

    root->addLayout(seekLayout);

    // --- Preview + log ---
    auto* bodyLayout = new QHBoxLayout();

    // 프리뷰는 카메라 비율을 유지한다. 실제 카메라 해상도는 첫 프레임이 오면 DrawFrame에서 다시 맞춘다.
    m_preview = new PreviewWidget(this);
    m_preview->SetAspect(QSize(WIDTH, HEIGHT));
    m_preview->SetResizedCallback([this]() { SchedulePreviewAspectFix(); });

    m_listLog = new QListWidget(this);
    m_listLog->setMaximumWidth(320);

    bodyLayout->addWidget(m_preview, 1);
    bodyLayout->addWidget(m_listLog);

    root->addLayout(bodyLayout, 1);

    connect(m_btnStartStop, &QPushButton::clicked, this, &MainWindow::onStartStopClicked);
    connect(m_btnPauseResume, &QPushButton::clicked, this, &MainWindow::onPauseResumeClicked);
    connect(m_btnRecordSave, &QPushButton::clicked, this, &MainWindow::onRecordSaveClicked);
    connect(m_btnBrowseRaw, &QPushButton::clicked, this, &MainWindow::onBrowseRawClicked);
    connect(m_btnBrowseOutput, &QPushButton::clicked, this, &MainWindow::onBrowseOutputClicked);
    connect(m_sliderPosition, &QSlider::sliderMoved, this, &MainWindow::onSliderMoved);
    connect(m_sliderPosition, &QSlider::sliderReleased, this, &MainWindow::onSliderReleased);

    // File > Mode와 Source 그룹의 라디오 버튼은 같은 선택을 나타내는 두 개의 창일 뿐이므로,
    // 어느 쪽을 눌러도 서로 맞춰지게 양방향으로 이어준다.
    connect(m_actionModeLive, &QAction::triggered, this, [this]() { m_radioLive->setChecked(true); });
    connect(m_actionModeRaw, &QAction::triggered, this, [this]() { m_radioRaw->setChecked(true); });
    connect(m_radioLive, &QRadioButton::toggled, this, [this](bool checked) { if (checked) m_actionModeLive->setChecked(true); });
    connect(m_radioRaw, &QRadioButton::toggled, this, [this](bool checked) { if (checked) m_actionModeRaw->setChecked(true); });

    // 모드가 바뀌면 소스 텍스트 박스(RAW 경로 <-> 카메라 식별자)를 갈아 끼운다.
    connect(m_radioLive, &QRadioButton::toggled, this, &MainWindow::onSourceModeToggled);

    // RAW 모드에서 사용자가 경로를 직접 입력하면 m_rawFilePath 백업도 같이 최신화한다
    // (textEdited는 프로그램적 setText에는 반응하지 않으므로 무한 루프 걱정이 없다).
    connect(m_editRawPath, &QLineEdit::textEdited, this, [this](const QString& text)
    {
        if (!m_radioLive->isChecked())
        {
            m_rawFilePath = text;
        }
    });

    // File > Open File / Set Output Path는 각각 기존 Browse... 버튼과 완전히 같은 동작을 한다.
    connect(m_actionOpenFile, &QAction::triggered, this, &MainWindow::onBrowseRawClicked);
    connect(m_actionSetOutputPath, &QAction::triggered, this, &MainWindow::onBrowseOutputClicked);

    RetranslateUi();
}

ShotTriggerConfig MainWindow::ReadConfigFromUI() const
{
    ShotTriggerConfig cfg;

    cfg.readySeconds = m_editReadySec->text().toDouble();
    cfg.preCaptureSeconds = m_editPreCaptureSec->text().toDouble();
    cfg.postCaptureSeconds = m_editPostCaptureSec->text().toDouble();
    cfg.stableMovePx = m_editStablePx->text().toFloat();
    cfg.shotSpeedPxPerSec = m_editShotSpeed->text().toFloat();
    cfg.directionConsistentFrames = std::max(1, m_editDirConsistentFrames->text().toInt());
    cfg.maxDirectionDeviationDeg = m_editMaxDirDeviationDeg->text().toFloat();
    cfg.missToleranceUs = static_cast<lli>(m_editMissToleranceMs->text().toDouble() * 1000.0);

    return cfg;
}

void MainWindow::AppendLog(const QString& msg)
{
    const QString line = QStringLiteral("[%1] %2")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")))
        .arg(msg);

    m_listLog->addItem(line);
    m_listLog->scrollToBottom();
}

void MainWindow::UpdateStateLabel(ShotState state)
{
    m_labelState->setText(FormatShotState(state));
}

void MainWindow::UpdateRunButtons()
{
    switch (m_runState)
    {
    case RunState::Idle:
        m_btnStartStop->setText(Tr(QStringLiteral("Start"), QStringLiteral("시작")));
        m_btnStartStop->setEnabled(true);
        m_btnPauseResume->setText(Tr(QStringLiteral("Pause"), QStringLiteral("멈춤")));
        m_btnPauseResume->setEnabled(false);
        break;
    case RunState::Running:
        m_btnStartStop->setText(Tr(QStringLiteral("Stop"), QStringLiteral("중단")));
        m_btnStartStop->setEnabled(true);
        m_btnPauseResume->setText(Tr(QStringLiteral("Pause"), QStringLiteral("멈춤")));
        m_btnPauseResume->setEnabled(true);
        break;
    case RunState::Paused:
        m_btnStartStop->setText(Tr(QStringLiteral("Stop"), QStringLiteral("중단")));
        m_btnStartStop->setEnabled(true);
        m_btnPauseResume->setText(Tr(QStringLiteral("Resume"), QStringLiteral("재개")));
        m_btnPauseResume->setEnabled(true);
        break;
    }

    // Record/Save 버튼: 녹화 중이면 "Save"(누르면 저장 종료), 아니면 "Record"(누르면 수동 녹화 시작).
    // 활성화 조건: Live 카메라 모드로 Start된 상태(Running/Paused)일 때만. RAW 재생 모드나 Idle에서는
    // 수동 녹화가 의미 없으므로 비활성화.
    m_btnRecordSave->setText(m_manualRecording
        ? Tr(QStringLiteral("Save"), QStringLiteral("저장"))
        : Tr(QStringLiteral("Record"), QStringLiteral("녹화")));
    m_btnRecordSave->setEnabled(m_liveMode && m_runState != RunState::Idle);
    // 녹화 중에는 형식을 바꿀 수 없다(이미 PNG/RAW 중 하나로 쓰고 있으므로).
    m_comboRecordFormat->setEnabled(!m_manualRecording);
}

QString MainWindow::Tr(const QString& en, const QString& ko) const
{
    return m_language == AppLanguage::Korean ? ko : en;
}

void MainWindow::SetLanguage(AppLanguage lang)
{
    if (m_language == lang)
    {
        return;
    }

    m_language = lang;
    RetranslateUi();
}

void MainWindow::RetranslateUi()
{
    setWindowTitle(QStringLiteral("EventProcessing.DiagQt"));

    m_menuFile->setTitle(Tr(QStringLiteral("File"), QStringLiteral("파일")));
    m_menuMode->setTitle(Tr(QStringLiteral("Mode"), QStringLiteral("모드")));
    m_actionModeLive->setText(Tr(QStringLiteral("Live camera"), QStringLiteral("라이브 카메라")));
    m_actionModeRaw->setText(Tr(QStringLiteral("RAW file"), QStringLiteral("RAW 파일")));
    m_actionOpenFile->setText(Tr(QStringLiteral("Open File..."), QStringLiteral("파일 열기...")));
    m_actionSetOutputPath->setText(Tr(QStringLiteral("Set Output Path..."), QStringLiteral("산출물 경로 설정...")));

    m_menuSettings->setTitle(Tr(QStringLiteral("Settings"), QStringLiteral("설정")));
    m_menuLanguage->setTitle(Tr(QStringLiteral("Language"), QStringLiteral("언어")));
    // 언어 이름 자체(English/한국어)는 관례상 항상 그 언어로 표시하고 번역하지 않는다.

    m_menuAbout->setTitle(Tr(QStringLiteral("About"), QStringLiteral("정보")));
    m_actionAboutVersion->setText(Tr(QStringLiteral("Version"), QStringLiteral("버전")));
    m_actionAboutLicense->setText(Tr(QStringLiteral("License"), QStringLiteral("라이센스")));

    m_boxSource->setTitle(Tr(QStringLiteral("Source"), QStringLiteral("입력 소스")));
    m_radioLive->setText(Tr(QStringLiteral("Live camera"), QStringLiteral("라이브 카메라")));
    m_radioRaw->setText(Tr(QStringLiteral("RAW file"), QStringLiteral("RAW 파일")));
    m_btnBrowseRaw->setText(Tr(QStringLiteral("Browse..."), QStringLiteral("찾아보기...")));
    // 소스 박스의 안내 문구/카메라 식별자 라벨도 새 언어로 다시 채운다.
    UpdateSourceBox();

    m_boxOutput->setTitle(Tr(QStringLiteral("Output"), QStringLiteral("출력")));
    m_btnBrowseOutput->setText(Tr(QStringLiteral("Browse..."), QStringLiteral("찾아보기...")));

    m_boxShotTrigger->setTitle(Tr(QStringLiteral("Shot Trigger"), QStringLiteral("샷 트리거")));

    m_boxCalibration->setTitle(Tr(QStringLiteral("Calibration"), QStringLiteral("캘리브레이션")));
    m_checkCalibMode->setText(Tr(QStringLiteral("Calibration Mode"), QStringLiteral("캘리브레이션 모드")));
    m_labelAccumMs->setText(Tr(QStringLiteral("Accumulation (ms)"), QStringLiteral("누적 시간 (ms)")));
    m_editAccumMs->setToolTip(Tr(
        QStringLiteral(
            "Temporal window (milliseconds) of events accumulated into one\n"
            "calibration image. Longer windows give denser edges but blur fast\n"
            "checkerboard motion. A typical starting point is 50-100 ms; adjust\n"
            "for your lighting and how fast you move the checkerboard."),
        QStringLiteral(
            "하나의 calibration 이미지에 누적할 event 시간 창(밀리초)입니다.\n"
            "길수록 edge가 촘촘해지지만 빠르게 움직이는 checkerboard는 번져\n"
            "보입니다. 보통 50~100 ms에서 시작해 조명과 checkerboard 이동\n"
            "속도에 맞춰 조정합니다.")));

    m_labelCheckerboard->setText(Tr(QStringLiteral("Checkerboard"), QStringLiteral("체커보드")));
    m_labelCbRows->setText(Tr(QStringLiteral("Rows"), QStringLiteral("행")));
    m_labelCbCols->setText(Tr(QStringLiteral("Columns"), QStringLiteral("열")));
    m_labelCbSquareMm->setText(Tr(QStringLiteral("Square (mm)"), QStringLiteral("한 칸 (mm)")));
    m_editCbRows->setToolTip(Tr(
        QStringLiteral("Number of INNER corners along the vertical direction\n"
                       "(squares per column minus 1)."),
        QStringLiteral("세로 방향 내부 코너 수(세로 칸 수 - 1)입니다.")));
    m_editCbCols->setToolTip(Tr(
        QStringLiteral("Number of INNER corners along the horizontal direction\n"
                       "(squares per row minus 1)."),
        QStringLiteral("가로 방향 내부 코너 수(가로 칸 수 - 1)입니다.")));
    m_editCbSquareMm->setToolTip(Tr(
        QStringLiteral("Physical size of one checkerboard square in millimeters.\n"
                       "Used later to scale the intrinsic calibration."),
        QStringLiteral("체커보드 한 칸의 실제 크기(mm)입니다.\n"
                       "이후 intrinsic calibration의 스케일에 사용됩니다.")));

    m_btnCaptureSample->setText(Tr(QStringLiteral("Capture Sample"), QStringLiteral("샘플 캡처")));
    m_btnRemoveLastSample->setText(Tr(QStringLiteral("Remove Last"), QStringLiteral("마지막 제거")));
    m_btnClearSamples->setText(Tr(QStringLiteral("Clear"), QStringLiteral("전체 삭제")));
    m_btnRunCalibration->setText(Tr(QStringLiteral("Run Calibration"), QStringLiteral("캘리브레이션 실행")));
    m_btnSaveCalibration->setText(Tr(QStringLiteral("Save Calibration..."), QStringLiteral("캘리브레이션 저장...")));
    m_btnLoadCalibration->setText(Tr(QStringLiteral("Load Calibration..."), QStringLiteral("캘리브레이션 불러오기...")));
    m_btnSaveCalibration->setToolTip(Tr(
        QStringLiteral("Save the last calibration result to a YAML/XML file\n"
                       "(OpenCV FileStorage): image size, fx/fy/cx/cy, distortion,\n"
                       "RMS error, checkerboard settings, number of observations."),
        QStringLiteral("마지막 calibration 결과를 YAML/XML 파일로 저장합니다\n"
                       "(OpenCV FileStorage): 이미지 크기, fx/fy/cx/cy, 왜곡계수,\n"
                       "RMS 오차, 체커보드 설정, observation 개수.")));
    m_btnRunCalibration->setToolTip(Tr(
        QStringLiteral("Run intrinsic calibration (cv::calibrateCamera) on the collected\n"
                       "observations. Needs at least 3 samples; many well-spread poses give\n"
                       "a better result. Outputs fx, fy, cx, cy, distortion and RMS error."),
        QStringLiteral("수집된 observation으로 intrinsic calibration(cv::calibrateCamera)을\n"
                       "실행합니다. 최소 3장이 필요하며, 다양한 pose가 많을수록 좋습니다.\n"
                       "fx, fy, cx, cy, 왜곡계수, RMS 오차를 출력합니다.")));
    m_btnCaptureSample->setToolTip(Tr(
        QStringLiteral("Save the checkerboard detected in the most recent calibration\n"
                       "image as one calibration observation (objectPoints/imagePoints/\n"
                       "timestamp). Move the board to a new pose before each capture."),
        QStringLiteral("가장 최근 calibration 이미지에서 검출된 체커보드를 하나의\n"
                       "observation(objectPoints/imagePoints/timestamp)으로 저장합니다.\n"
                       "캡처할 때마다 보드를 새로운 pose로 옮기세요.")));
    UpdateCalibrationSampleUi();

    // 상태 라벨은 실행 상황에 따라 갱신되므로, 여기서는 기본(대기) 문구만 채운다.
    if (m_calibImageCount == 0)
    {
        m_labelCalibStatus->setText(Tr(QStringLiteral("Calibration image: -"),
                                       QStringLiteral("calibration 이미지: -")));
    }

    m_boxBias->setTitle(Tr(QStringLiteral("Camera Bias"), QStringLiteral("카메라 Bias")));
    m_btnSaveBias->setText(Tr(QStringLiteral("Save Bias..."), QStringLiteral("Bias 저장...")));
    m_btnLoadBias->setText(Tr(QStringLiteral("Load Bias..."), QStringLiteral("Bias 불러오기...")));
    UpdateBiasStatusLabel();

    // 이미 채워진 bias 행이 있다면(언어를 바꿀 때) 설명 툴팁도 새 언어에 맞게 다시 적용한다.
    for (const BiasControlRow& row : m_biasRows)
    {
        ApplyBiasTooltip(row);
    }

    m_labelReadySec->setText(Tr(QStringLiteral("Ready (sec)"), QStringLiteral("정지 유지 시간 (초)")));
    m_labelPreCaptureSec->setText(Tr(QStringLiteral("Pre-capture (sec)"), QStringLiteral("사전 저장 시간 (초)")));
    m_labelPostCaptureSec->setText(Tr(QStringLiteral("Post-capture (sec)"), QStringLiteral("사후 저장 시간 (초)")));
    m_labelStablePx->setText(Tr(QStringLiteral("Stable move (px)"), QStringLiteral("허용 흔들림 (px)")));
    m_labelShotSpeed->setText(Tr(QStringLiteral("Shot speed (px/s)"), QStringLiteral("샷 속도 (px/s)")));
    m_labelDirConsistentFrames->setText(Tr(QStringLiteral("Direction consistent frames"), QStringLiteral("방향 일관성 확인 구간 수")));
    m_labelMaxDirDeviationDeg->setText(Tr(QStringLiteral("Max direction deviation (deg)"), QStringLiteral("최대 방향 편차 (도)")));
    m_labelMissToleranceMs->setText(Tr(QStringLiteral("Miss tolerance (ms)"), QStringLiteral("검출 유실 허용 시간 (ms)")));
    m_labelWindowUs->setText(Tr(QStringLiteral("Window (us)"), QStringLiteral("처리 윈도우 (us)")));

    m_editReadySec->setToolTip(Tr(
        QStringLiteral(
            "How long (seconds) the ball must stay still at the same spot\n"
            "before the state machine enters READY."),
        QStringLiteral(
            "공이 같은 위치에서 이 시간(초) 이상 멈춰 있어야\n"
            "READY 상태로 전환됩니다.")));
    m_editPreCaptureSec->setToolTip(Tr(
        QStringLiteral(
            "How many seconds of buffered frames BEFORE the Impact frame\n"
            "to include when saving the Trajectory (TRJCT) capture."),
        QStringLiteral(
            "Impact 프레임 이전 몇 초 분량의 버퍼링된 프레임을\n"
            "Trajectory(TRJCT) 저장에 포함할지 지정합니다.")));
    m_editPostCaptureSec->setToolTip(Tr(
        QStringLiteral(
            "How many seconds AFTER the Impact frame to keep saving frames\n"
            "during Trajectory (TRJCT), before returning to SEARCHING."),
        QStringLiteral(
            "Impact 프레임 이후 몇 초 동안 Trajectory(TRJCT) 상태로\n"
            "프레임을 계속 저장한 뒤 SEARCHING으로 복귀할지 지정합니다.")));
    m_editStablePx->setToolTip(Tr(
        QStringLiteral(
            "Maximum center-point jitter (pixels) still counted as \"stationary\"\n"
            "while in READY. Also the threshold used to detect the first frame\n"
            "the ball leaves that spot (the start of a possible shot)."),
        QStringLiteral(
            "READY 상태에서 \"정지\"로 인정할 최대 중심점 흔들림(픽셀)입니다.\n"
            "또한 공이 그 위치를 벗어난 첫 프레임(샷 시작 후보)을\n"
            "판단하는 기준이기도 합니다.")));
    m_editShotSpeed->setToolTip(Tr(
        QStringLiteral(
            "Minimum center-point speed (pixels/second) a movement must reach,\n"
            "in addition to direction consistency, to count toward confirming\n"
            "Impact."),
        QStringLiteral(
            "방향 일관성과 별개로, 이동이 Impact 확정에 반영되려면\n"
            "최소한 이 이상의 중심점 이동 속도(픽셀/초)가 필요합니다.")));
    m_editDirConsistentFrames->setToolTip(Tr(
        QStringLiteral(
            "How many consecutive direction comparisons must stay within\n"
            "\"Max direction deviation\" before a movement is confirmed as a real\n"
            "shot (Impact) rather than zigzag noise."),
        QStringLiteral(
            "잡음/지그재그가 아니라 실제 샷(Impact)으로 확정하려면,\n"
            "연속된 방향 비교가 \"최대 방향 편차\" 이내로 몇 구간\n"
            "연속돼야 하는지를 지정합니다.")));
    m_editMaxDirDeviationDeg->setToolTip(Tr(
        QStringLiteral(
            "Maximum angle (degrees) allowed between consecutive movement\n"
            "vectors while confirming a shot. A bigger change is treated as\n"
            "zigzag/noise, which resets back to SEARCHING."),
        QStringLiteral(
            "샷을 확정하는 동안 연속된 이동 벡터 사이에 허용하는\n"
            "최대 각도(도)입니다. 이보다 크게 꺾이면 지그재그/잡음으로\n"
            "간주해 SEARCHING으로 리셋됩니다.")));
    m_editMissToleranceMs->setToolTip(Tr(
        QStringLiteral(
            "How long (milliseconds) a brief ball-detection dropout is tolerated\n"
            "without resetting the state. A stationary ball produces very few\n"
            "events, so detection can blink out for a moment even though the\n"
            "ball hasn't actually moved."),
        QStringLiteral(
            "짧은 공 검출 유실을 상태 리셋 없이 허용하는 시간(밀리초)입니다.\n"
            "정지된 공은 이벤트가 거의 없어 실제로는 움직이지 않았어도\n"
            "한순간 검출이 끊길 수 있습니다.")));
    m_editWindowUs->setToolTip(Tr(
        QStringLiteral(
            "Event-accumulation window length (microseconds): how often a new\n"
            "frame is built and the ball position is re-evaluated."),
        QStringLiteral(
            "이벤트 누적 윈도우 길이(마이크로초): 새 프레임을 만들고\n"
            "공 위치를 다시 평가하는 주기입니다.")));

    m_labelStateCaption->setText(Tr(QStringLiteral("State:"), QStringLiteral("상태:")));
    m_comboRecordFormat->setItemText(0, Tr(QStringLiteral("Frames (PNG)"), QStringLiteral("프레임 (PNG)")));
    m_comboRecordFormat->setItemText(1, Tr(QStringLiteral("RAW"), QStringLiteral("RAW")));
    m_comboRecordFormat->setToolTip(Tr(
        QStringLiteral("Recording format. Frames: saves each rendered preview frame as PNG into a manual_* folder. "
                       "RAW: saves the camera's original event stream as a manual_*.raw file (can be replayed in RAW file mode)."),
        QStringLiteral("녹화 형식. 프레임: 화면에 그린 프레임을 manual_* 폴더에 PNG로 저장. "
                       "RAW: 카메라 원본 이벤트를 manual_*.raw 파일로 저장(RAW 파일 모드에서 다시 재생 가능).")));

    UpdateRunButtons();
}

void MainWindow::DrawFrame(const cv::Mat& bgrFrame)
{
    if (bgrFrame.empty() || bgrFrame.type() != CV_8UC3 || m_preview == nullptr)
    {
        return;
    }

    // 카메라(또는 RAW 파일)의 실제 해상도가 지금 비율과 다르면 프리뷰 비율을 바꾸고 창을 맞춘다.
    // 스로틀보다 먼저 확인해서 첫 프레임에 바로 반영되게 한다.
    const QSize frameSize(bgrFrame.cols, bgrFrame.rows);
    if (frameSize != m_preview->Aspect())
    {
        m_preview->SetAspect(frameSize);
        FitWindowToCamera();
    }

    // 페인트 throttle: 워커가 올리는 프레임 속도(최대 100fps)를 다 그리면 UI가 뒤처져 큐가 쌓이므로,
    // 마지막 실제 페인트 이후 kMinDrawIntervalMs가 지나지 않았으면 이번 프레임은 그리지 않고 건너뛴다.
    // (호출부는 프레임 처리를 이미 마친 뒤 이 함수를 부르므로, 건너뛰어도 처리 로직에는 영향이 없다.)
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (m_lastDrawMs != 0 && (nowMs - m_lastDrawMs) < kMinDrawIntervalMs)
    {
        return;
    }
    m_lastDrawMs = nowMs;

    const cv::Mat safe = bgrFrame.isContinuous() ? bgrFrame : bgrFrame.clone();

    const QImage image(safe.data, safe.cols, safe.rows, static_cast<int>(safe.step), QImage::Format_RGB888);

    // 스케일은 PreviewWidget이 그릴 때 위젯 크기에 맞춰 한다(창 크기를 바꿔도 즉시 반영).
    m_preview->SetImage(QPixmap::fromImage(image.rgbSwapped()));
}

lli MainWindow::SliderValueToTimestamp(int value) const
{
    if (!m_seekRangeKnown || m_seekEndUs <= m_seekStartUs)
    {
        return m_seekStartUs;
    }

    const double t = static_cast<double>(value) / static_cast<double>(kSliderResolution);
    return m_seekStartUs + static_cast<lli>(t * static_cast<double>(m_seekEndUs - m_seekStartUs));
}

int MainWindow::TimestampToSliderValue(lli timestampUs) const
{
    if (!m_seekRangeKnown || m_seekEndUs <= m_seekStartUs)
    {
        return 0;
    }

    const double t = static_cast<double>(timestampUs - m_seekStartUs) / static_cast<double>(m_seekEndUs - m_seekStartUs);
    return static_cast<int>(std::clamp(t, 0.0, 1.0) * kSliderResolution);
}

QString MainWindow::FormatTimeUs(lli us)
{
    if (us < 0)
    {
        us = 0;
    }

    const double totalSeconds = static_cast<double>(us) / 1000000.0;
    const int minutes = static_cast<int>(totalSeconds) / 60;
    const double seconds = totalSeconds - minutes * 60;

    return QStringLiteral("%1:%2")
        .arg(minutes)
        .arg(seconds, 4, 'f', 1, QChar('0'));
}

void MainWindow::UpdateTimeLabel(lli currentUs)
{
    if (!m_seekRangeKnown)
    {
        m_labelTime->setText(FormatTimeUs(currentUs) + QStringLiteral(" / --:--.-"));
        return;
    }

    const lli durationUs = m_seekEndUs - m_seekStartUs;
    const lli relativeUs = std::clamp(currentUs - m_seekStartUs, static_cast<lli>(0), durationUs);

    m_labelTime->setText(FormatTimeUs(relativeUs) + QStringLiteral(" / ") + FormatTimeUs(durationUs));
}

void MainWindow::SeekTo(lli timestampUs)
{
    if (!m_running || !m_seekRangeKnown)
    {
        return;
    }

    const lli clamped = std::clamp(timestampUs, m_seekStartUs, m_seekEndUs);

    if (!m_stream.Seek(clamped))
    {
        AppendLog(QStringLiteral("Seek failed"));
        return;
    }

    m_sliderPosition->blockSignals(true);
    m_sliderPosition->setValue(TimestampToSliderValue(clamped));
    m_sliderPosition->blockSignals(false);
    UpdateTimeLabel(clamped);
}

void MainWindow::StartCaptureSave()
{
    const QDateTime now = QDateTime::currentDateTime();
    const QString folder = QStringLiteral("%1/shot_%2")
        .arg(m_outputDir)
        .arg(now.toString(QStringLiteral("yyyyMMdd_HHmmss")));

    std::error_code ec;
    fs::create_directories(ToNativePath(m_outputDir), ec);
    fs::create_directories(ToNativePath(folder), ec);

    m_currentCaptureDir = folder;
    m_captureFrameIndex = 0;
    m_capturingNow = true;
}

void MainWindow::SaveCaptureFrame(const cv::Mat& bgrFrame)
{
    if (!m_capturingNow || bgrFrame.empty())
    {
        return;
    }

    const QString filename = QStringLiteral("%1/frame_%2.png")
        .arg(m_currentCaptureDir)
        .arg(m_captureFrameIndex, 4, 10, QChar('0'));

    cv::imwrite(ToNativePath(filename).string(), bgrFrame);

    ++m_captureFrameIndex;
}

void MainWindow::FinishCaptureSave()
{
    m_capturingNow = false;
}

void MainWindow::onRecordSaveClicked()
{
    if (m_manualRecording)
    {
        StopManualRecord();
    }
    else
    {
        StartManualRecord();
    }
    UpdateRunButtons(); // Record <-> Save 라벨 갱신
}

void MainWindow::StartManualRecord()
{
    // 자동 샷 캡처(shot_*)와 구분되도록 manual_* 이름으로 저장한다.
    const QDateTime now = QDateTime::currentDateTime();
    const QString base = QStringLiteral("%1/manual_%2")
        .arg(m_outputDir)
        .arg(now.toString(QStringLiteral("yyyyMMdd_HHmmss")));
    const bool raw = m_comboRecordFormat->currentIndex() == 1;

    std::error_code ec;
    fs::create_directories(ToNativePath(m_outputDir), ec);

    QString target;
    if (raw)
    {
        // RAW: 카메라 원본 이벤트를 SDK가 직접 파일로 기록한다(프레임 콜백과 무관).
        target = base + QStringLiteral(".raw");
        if (!m_stream.StartRecording(target.toStdString()))
        {
            AppendLog(QStringLiteral("RAW recording failed to start: %1")
                .arg(QString::fromStdString(m_stream.LastError())));
            return;
        }
    }
    else
    {
        target = base;
        fs::create_directories(ToNativePath(target), ec);
    }

    // 녹화 상태는 워커 스레드(SaveManualFrame)도 읽으므로 m_procMutex로 보호한다.
    {
        std::lock_guard<std::mutex> lock(m_procMutex);
        m_manualRecordDir = target;
        m_manualRecordFrameIndex = 0;
        m_manualRecordRaw = raw;
        m_manualRecording = true;
    }

    AppendLog(QStringLiteral("Manual recording started (%1): %2")
        .arg(raw ? QStringLiteral("RAW") : QStringLiteral("PNG"))
        .arg(target));
}

void MainWindow::SaveManualFrame(const cv::Mat& bgrFrame)
{
    if (!m_manualRecording || m_manualRecordRaw || bgrFrame.empty())
    {
        return;
    }

    const QString filename = QStringLiteral("%1/frame_%2.png")
        .arg(m_manualRecordDir)
        .arg(m_manualRecordFrameIndex, 4, 10, QChar('0'));

    cv::imwrite(ToNativePath(filename).string(), bgrFrame);

    ++m_manualRecordFrameIndex;
}

void MainWindow::StopManualRecord()
{
    int frames = 0;
    QString dir;
    bool raw = false;
    {
        std::lock_guard<std::mutex> lock(m_procMutex);
        if (!m_manualRecording)
        {
            return;
        }
        m_manualRecording = false;
        frames = m_manualRecordFrameIndex;
        dir = m_manualRecordDir;
        raw = m_manualRecordRaw;
        m_manualRecordRaw = false;
    }

    if (raw)
    {
        // 스트림을 멈추기(m_stream.Stop) 전에 호출돼야 파일이 정상적으로 닫힌다.
        // StopStream과 closeEvent는 m_stream.Stop() 전에 이 함수를 부른다.
        if (!m_stream.StopRecording())
        {
            AppendLog(QStringLiteral("RAW recording stop reported an error: %1")
                .arg(QString::fromStdString(m_stream.LastError())));
        }
        AppendLog(QStringLiteral("Manual recording saved (RAW): %1").arg(dir));
        return;
    }

    AppendLog(QStringLiteral("Manual recording saved: %1 frame(s) to %2")
        .arg(frames)
        .arg(dir));
}

void MainWindow::PushPreRollFrame(const std::shared_ptr<FrameMessage>& msg)
{
    m_preRollBuffer.push_back(msg);

    const lli preRollUs = static_cast<lli>(m_activeConfig.preCaptureSeconds * 1000000.0);

    while (!m_preRollBuffer.empty()
        && (msg->windowStartUs - m_preRollBuffer.front()->windowStartUs) > preRollUs)
    {
        m_preRollBuffer.pop_front();
    }
}

void MainWindow::FlushPreRollBuffer(lli impactUs, WorkerUiUpdate& upd)
{
    // 워커 스레드에서 호출된다(HandleFrameOnWorker, m_procMutex 보유). AppendLog(UI 위젯) 대신
    // upd.logs에 넣어 UI 스레드에서 표시하게 한다.
    const lli preRollStartUs = impactUs - static_cast<lli>(m_activeConfig.preCaptureSeconds * 1000000.0);

    int savedCount = 0;

    for (const auto& buffered : m_preRollBuffer)
    {
        if (buffered->windowStartUs >= preRollStartUs)
        {
            SaveCaptureFrame(buffered->frame);
            ++savedCount;
        }
    }

    m_preRollBuffer.clear();

    upd.logs << QStringLiteral("Trajectory capture started (%1 pre-roll frame(s))").arg(savedCount);
}

void MainWindow::onStartStopClicked()
{
    if (m_runState == RunState::Idle)
    {
        StartStream();
    }
    else
    {
        StopStream(QStringLiteral("Stopped"));
    }
}

void MainWindow::onPauseResumeClicked()
{
    switch (m_runState)
    {
    case RunState::Running:
        PauseStream();
        break;
    case RunState::Paused:
        ResumeStream();
        break;
    case RunState::Idle:
        break;
    }
}

void MainWindow::StartStream()
{
    if (m_runState != RunState::Idle)
    {
        return;
    }

    const QString rawPath = m_editRawPath->text();
    m_outputDir = m_editOutputDir->text();

    std::error_code ec;
    fs::create_directories(ToNativePath(m_outputDir), ec);

    lli windowUs = m_editWindowUs->text().toLongLong();
    if (windowUs <= 0)
    {
        windowUs = 10000;
    }

    m_activeConfig = ReadConfigFromUI();
    m_trigger = ShotTrigger(m_activeConfig);
    m_lastLoggedState = ShotState::Searching;  // 새 실행은 트리거 초기 상태(Searching)에서 시작
    m_capturingNow = false;
    m_captureFrameIndex = 0;
    m_preRollBuffer.clear();

    m_gotFirstFrame = false;
    m_seekRangeKnown = false;
    m_seekStartUs = 0;
    m_seekEndUs = 0;
    m_sliderPosition->setEnabled(false);
    m_sliderPosition->setValue(0);
    m_labelTime->setText(QStringLiteral("--:--.- / --:--.-"));

    const bool live = m_radioLive->isChecked();
    // LiveEventStream::Start()가 이 문자열을 Utf8ToPath()로 변환하므로(LiveEventStream.cpp),
    // 여기서는 native 인코딩으로 바꾸지 않고 UTF-8 그대로 넘긴다.
    const std::string rawPathStd = ToUtf8(rawPath);

    if (!live && rawPathStd.empty())
    {
        AppendLog(QStringLiteral("Please choose a RAW file, or select 'Live camera'."));
        return;
    }

    m_calibImageCount = 0;
    m_haveLastCalibDetection = false;  // 이전 실행의 검출 캐시를 캡처하지 않도록 초기화
    m_lastDrawMs = 0;                  // 새 실행의 첫 프레임은 즉시 그리도록 throttle 타이머 리셋

    // 아직 워커 스레드가 시작되지 않은 시점이므로(m_stream.Start 이전) 처리 상태를 락 없이 초기화해도
    // 안전하다. Calibration 설정은 UI 위젯에서 snapshot해 두고, 모드면 빌더를 미리 만든다.
    SnapshotCalibConfigFromUi();
    if (m_calibrationMode.load())
    {
        std::lock_guard<std::mutex> lock(m_procMutex);
        RebuildCalibBuilderLocked();
    }
    // UI로 넘길 우편함을 비워 이전 실행의 잔상이 적용되지 않게 한다.
    {
        std::lock_guard<std::mutex> lock(m_uiMutex);
        m_pendingUi = WorkerUiUpdate{};
    }
    // Calibration 중에는 BallDetector/ShotTrigger가 필요 없으므로 워커 스레드의 볼 검출을 끈다.
    m_stream.SetBallDetectionEnabled(!m_calibrationMode.load());

    // 콜백은 워커 스레드에서 호출된다. 여기서 모든 프레임 처리를 워커 스레드에서 수행하고(UI를 막지
    // 않음), 화면 표시에 필요한 데이터만 coalesce해 UI 스레드로 넘긴다(HandleFrameOnWorker 내부).
    const bool ok = m_stream.Start(
        live ? "" : rawPathStd.c_str(),
        windowUs,
        [this](const EventProcessingResult& result, const std::vector<Event>& events, lli startUs, lli endUs)
        {
            HandleFrameOnWorker(result, events, startUs, endUs);
        });

    if (!ok)
    {
        QString msg = QStringLiteral("Failed to start stream");
        const std::string& err = m_stream.LastError();
        if (!err.empty())
        {
            msg += QStringLiteral(": ") + QString::fromStdString(err);
        }
        AppendLog(msg);
        return;
    }

    m_running = true;
    m_liveMode = live;
    m_processingPaused = false;
    m_runState = RunState::Running;
    UpdateRunButtons();
    m_labelState->setText(QStringLiteral("SEARCHING"));
    AppendLog(live
        ? QStringLiteral("Started (live camera) - watching for shots")
        : QStringLiteral("Started (RAW playback)"));

    if (live)
    {
        PopulateBiasControls();
    }
    else
    {
        ClearBiasControls();
    }

    // Live 모드면 이제 카메라가 열렸으니 소스 박스에 식별자(시리얼 번호 등)를 채운다.
    UpdateSourceBox();
}

void MainWindow::PauseStream()
{
    if (m_runState != RunState::Running)
    {
        return;
    }

    if (m_liveMode)
    {
        // 카메라/미리보기는 그대로 흐르게 둔다(끼어든 상황이 지나가는 걸 볼 수 있도록). ShotTrigger
        // 갱신과 프레임 저장(녹화)만 건너뛴다 - HandleFrameOnWorker에서 m_processingPaused를 확인해 처리.
        m_processingPaused = true;
        AppendLog(QStringLiteral("PAUSED - live preview continues, recording suspended"));
    }
    else
    {
        // RAW 재생 자체를 멈춰서(카메라 정지) 더 이상 새 프레임이 오지 않게 한다 -> 화면이
        // 멈춘 그 자리에 그대로 남는다.
        if (!m_stream.Pause())
        {
            AppendLog(QStringLiteral("Pause failed"));
            return;
        }
        m_processingPaused = true;
        AppendLog(QStringLiteral("PAUSED - playback frozen"));
    }

    m_runState = RunState::Paused;
    UpdateRunButtons();
}

void MainWindow::ResumeStream()
{
    if (m_runState != RunState::Paused)
    {
        return;
    }

    if (!m_liveMode)
    {
        if (!m_stream.Resume())
        {
            AppendLog(QStringLiteral("Resume failed"));
            return;
        }
    }

    m_processingPaused = false;
    m_runState = RunState::Running;
    UpdateRunButtons();
    AppendLog(m_liveMode
        ? QStringLiteral("RESUMED - recording")
        : QStringLiteral("RESUMED - playback"));
}

void MainWindow::onPollStreamState()
{
    if (!m_running)
    {
        return;
    }

    if (!m_stream.IsRunning())
    {
        // RAW 파일이 끝까지 재생되어 LiveEventStream이 스스로 멈춘 경우. m_stream.Stop()은
        // 이미 멈춘 스트림에 대해서도 안전하게 호출할 수 있고(워커 스레드 join 보장),
        // Stop 버튼을 누른 것과 동일하게 UI 상태를 정리한다.
        StopStream(QStringLiteral("Playback finished (reached end of RAW file)"));
        return;
    }

    if (!m_seekRangeKnown && m_gotFirstFrame)
    {
        // 실제 프레임을 받기 전에는 카메라가 아직 완전히 준비되지 않았을 수 있어 여기로 오지
        // 않는다(위 m_gotFirstFrame 조건). 그 뒤에도 SDK가 탐색 범위를 못 정했을 수 있으므로
        // (Live 카메라라면 계속 실패함), 준비될 때까지 매 폴링마다 다시 시도한다.
        if (m_stream.GetSeekRange(m_seekStartUs, m_seekEndUs) && m_seekEndUs > m_seekStartUs)
        {
            m_seekRangeKnown = true;
            m_sliderPosition->setEnabled(true);
        }
    }
}

void MainWindow::StopStream(const QString& logMessage)
{
    // 수동 녹화 중에 Stop을 누르면, 녹화하던 것을 먼저 저장 처리(종료)하고 스트림을 멈춘다.
    // 프레임은 실시간으로 이미 디스크에 기록돼 있으므로, 여기서는 녹화를 마무리(로그 남기고
    // 상태 해제)만 하면 된다.
    if (m_manualRecording)
    {
        StopManualRecord();
    }

    m_stream.Stop();
    m_running = false;
    m_processingPaused = false;
    m_runState = RunState::Idle;
    UpdateRunButtons();

    m_labelState->setText(QStringLiteral("IDLE"));
    m_gotFirstFrame = false;
    m_seekRangeKnown = false;
    m_sliderPosition->setEnabled(false);
    m_sliderPosition->setValue(0);
    m_labelTime->setText(QStringLiteral("--:--.- / --:--.-"));
    m_preRollBuffer.clear();
    m_lastLoggedState = ShotState::Searching;

    // 워커가 멈춘 뒤(m_stream.Stop() 완료), 아직 적용되지 않은 표시 데이터를 비운다
    // (늦게 도착한 프레임이 방금 만든 검은 화면을 덮어쓰지 않도록).
    {
        std::lock_guard<std::mutex> lock(m_uiMutex);
        m_pendingUi = WorkerUiUpdate{};
    }

    ClearBiasControls();

    // 연결이 끊겼으니 소스 박스도 갱신한다(Live 모드면 카메라 식별자 -> 안내 문구로 복귀,
    // RAW 모드면 마지막 파일 경로 복원). m_running은 위에서 이미 false로 내려간 상태.
    UpdateSourceBox();

    // 처음(까만 화면)으로 되돌린다.
    m_preview->Clear();

    AppendLog(logMessage);
}

QFormLayout* MainWindow::FormColumnForBias(const QString& biasName) const
{
    // 왼쪽 열: bias_diff / bias_diff_off / bias_diff_on. 그 외(fo/hpf/refr 및 알려지지 않은
    // 이름)는 오른쪽 열.
    static const QStringList kColumn1 = {
        QStringLiteral("bias_diff"),
        QStringLiteral("bias_diff_off"),
        QStringLiteral("bias_diff_on"),
    };
    return kColumn1.contains(biasName) ? m_biasFormLeft : m_biasFormRight;
}

MainWindow::BiasControlRow MainWindow::CreateBiasRow(const QString& biasName, bool dynamic, QFormLayout* form)
{
    auto* container = new QWidget(m_boxBias);
    auto* rowLayout = new QHBoxLayout(container);
    rowLayout->setContentsMargins(0, 0, 0, 0);

    auto* slider = new QSlider(Qt::Horizontal, container);
    auto* valueLabel = new QLabel(QStringLiteral("--"), container);
    valueLabel->setMinimumWidth(48);
    valueLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);

    rowLayout->addWidget(slider, 1);
    rowLayout->addWidget(valueLabel);

    connect(slider, &QSlider::valueChanged, this, [this, biasName, valueLabel](int value)
    {
        valueLabel->setText(QString::number(value));
        // 사용자가 바꾼 값을 기억해 둔다(다음 Start 때 이 값으로 다시 적용됨). 이 핸들러는
        // 사용자 조작에서만 불린다 - 프로그램적 setValue는 blockSignals로 막아 두므로.
        m_savedBiasValues[biasName] = value;
        if (!m_stream.SetBias(biasName.toStdString(), value))
        {
            AppendLog(QStringLiteral("Failed to set bias '%1' to %2").arg(biasName).arg(value));
        }
    });

    form->addRow(biasName, container);

    BiasControlRow row;
    row.biasName = biasName;
    // 아직 연결 전이라 HAL 원문 설명이 없으므로, 알려진 이름이면 우리가 작성한 일반 설명으로
    // 채워 둔다(연결 후 PopulateBiasControls()가 HAL 원문이 있으면 영어 쪽만 덮어씀).
    const BiasDescriptionPair known = KnownBiasDescriptions().value(biasName, BiasDescriptionPair{ biasName, QString() });
    row.englishDescription = known.en;
    row.koreanDescription = known.ko;
    row.container = container;
    row.slider = slider;
    row.valueLabel = valueLabel;
    // addRow(QString, QWidget*)가 내부적으로 만든 이름 라벨은 labelForField()로만 접근할 수
    // 있다 - 슬라이더뿐 아니라 이름 위에 마우스를 올려도 같은 설명이 뜨게 하기 위함.
    row.nameLabel = form->labelForField(container);
    row.form = form;
    row.dynamic = dynamic;

    return row;
}

void MainWindow::ApplyBiasTooltip(const BiasControlRow& row)
{
    const QString tooltip = BiasTooltipFor(row);
    row.container->setToolTip(tooltip);
    row.slider->setToolTip(tooltip);
    if (row.nameLabel)
    {
        row.nameLabel->setToolTip(tooltip);
    }
}

QString MainWindow::BiasTooltipFor(const BiasControlRow& row) const
{
    if (m_language == AppLanguage::Korean && !row.koreanDescription.isEmpty())
    {
        return row.koreanDescription;
    }
    return row.englishDescription;
}

void MainWindow::UpdateBiasStatusLabel()
{
    m_labelBiasUnavailable->setText(m_biasConnected
        ? Tr(QStringLiteral("Connected - showing live values from the camera."),
             QStringLiteral("연결됨 - 카메라의 실제 값을 표시 중."))
        : Tr(QStringLiteral("Not connected - showing default IMX636 bias placeholders."),
             QStringLiteral("연결 안 됨 - 기본 IMX636 bias 값(자리표시자)을 표시 중.")));

    // 저장/불러오기는 카메라가 실제 연결되어 있을 때만 의미가 있다.
    if (m_btnSaveBias)
    {
        m_btnSaveBias->setEnabled(m_biasConnected);
    }
    if (m_btnLoadBias)
    {
        m_btnLoadBias->setEnabled(m_biasConnected);
    }
}

void MainWindow::SeedBiasPlaceholders()
{
    for (const QString& biasName : KnownBiasNames())
    {
        BiasControlRow row = CreateBiasRow(biasName, /*dynamic=*/false, FormColumnForBias(biasName));
        row.slider->setEnabled(false);
        ApplyBiasTooltip(row);
        m_biasRows.push_back(row);
    }
}

void MainWindow::ClearBiasControls()
{
    m_biasConnected = false;
    UpdateBiasStatusLabel();

    // 알려진 6종(dynamic=false)은 삭제하지 않고 자리표시자로 되돌리기만 한다. 실제 연결된
    // 카메라가 보고했던, 목록에 없던 추가 행(dynamic=true)만 제거한다 - 다음에 다른 카메라가
    // 연결되면 그 bias 목록이 다를 수 있으므로 남겨 둘 이유가 없다.
    std::vector<BiasControlRow> kept;
    for (const BiasControlRow& row : m_biasRows)
    {
        if (row.dynamic)
        {
            row.form->removeRow(row.container);
            continue;
        }

        row.slider->blockSignals(true);
        row.slider->setEnabled(false);
        row.slider->blockSignals(false);
        row.valueLabel->setText(QStringLiteral("--"));
        kept.push_back(row);
    }
    m_biasRows = std::move(kept);
}

void MainWindow::PopulateBiasControls(bool applySaved)
{
    const std::vector<eventcore::BiasSetting> biases = m_stream.GetBiases();
    if (biases.empty())
    {
        // I_LL_Biases 파실리티가 없는 소스(또는 이 카메라/펌웨어가 지원하지 않음) - 자리표시자
        // 상태로 되돌린다(알려진 6종 슬라이더 자체는 계속 보이되 비활성화됨).
        ClearBiasControls();
        return;
    }

    m_biasConnected = true;
    UpdateBiasStatusLabel();

    for (const eventcore::BiasSetting& bias : biases)
    {
        const QString biasName = QString::fromStdString(bias.name);

        auto it = std::find_if(m_biasRows.begin(), m_biasRows.end(),
            [&biasName](const BiasControlRow& row) { return row.biasName == biasName; });

        BiasControlRow* row = nullptr;
        if (it != m_biasRows.end())
        {
            row = &(*it);
        }
        else
        {
            // 알려진 6종에 없는 이름 - 이 카메라/펌웨어가 보고한 추가 bias용 행을 새로 만든다.
            m_biasRows.push_back(CreateBiasRow(biasName, /*dynamic=*/true, FormColumnForBias(biasName)));
            row = &m_biasRows.back();
        }

        // 표시/적용할 값 결정.
        int targetValue = bias.value;
        if (bias.modifiable)
        {
            const auto savedIt = m_savedBiasValues.find(biasName);
            if (applySaved && savedIt != m_savedBiasValues.end())
            {
                // 기억해 둔 값(기본값 또는 사용자가 마지막으로 바꾼 값)을 카메라 범위 안으로
                // clamp해서 카메라에 적용한다.
                targetValue = std::clamp(savedIt.value(), bias.minValue, bias.maxValue);
                if (targetValue != bias.value && !m_stream.SetBias(bias.name, targetValue))
                {
                    // 적용 실패 시(범위 밖 등) 카메라가 실제로 들고 있는 값으로 되돌린다.
                    targetValue = bias.value;
                }
                m_savedBiasValues[biasName] = targetValue;
            }
            else if (!applySaved)
            {
                // .bias 파일 로드 직후 등: 카메라에 이미 반영된 값을 그대로 반영하고, 기억 값도
                // 그 값으로 채택한다(다음 Start 때 로드된 값이 유지되도록).
                m_savedBiasValues[biasName] = targetValue;
            }
        }

        row->slider->blockSignals(true);
        row->slider->setRange(bias.minValue, bias.maxValue);
        row->slider->setValue(targetValue);
        row->slider->setEnabled(bias.modifiable);
        row->slider->blockSignals(false);
        row->valueLabel->setText(QString::number(targetValue));

        // HAL이 실제 영어 설명을 보고했다면(비어 있지 않다면) 그 원문으로 덮어쓴다 - 연결 전
        // 자리표시자로 채워 뒀던 우리 설명보다 이쪽이 진짜 출처 있는 정보이므로 우선한다.
        if (!bias.description.empty())
        {
            row->englishDescription = QString::fromStdString(bias.description);
        }

        ApplyBiasTooltip(*row);
    }
}

void MainWindow::onBrowseRawClicked()
{
    const QString path = QFileDialog::getOpenFileName(
        this,
        Tr(QStringLiteral("Select RAW file"), QStringLiteral("RAW 파일 선택")),
        QString(),
        Tr(QStringLiteral("Metavision RAW (*.raw);;All Files (*)"), QStringLiteral("Metavision RAW (*.raw);;모든 파일 (*)")));

    if (!path.isEmpty())
    {
        // m_rawFilePath를 먼저 갱신해 둔다: 아래 setChecked(true)가 RAW 모드로 전환하면서
        // onSourceModeToggled -> UpdateSourceBox()로 이 값을 박스에 복원하기 때문. 이미 RAW
        // 모드였다면 toggle 신호가 안 나므로 setText로 직접 표시도 해 준다.
        m_rawFilePath = path;
        m_radioRaw->setChecked(true);
        m_editRawPath->setText(path);
    }
}

void MainWindow::onSaveBiasClicked()
{
    if (!m_biasConnected)
    {
        return;
    }

    QString path = QFileDialog::getSaveFileName(
        this,
        Tr(QStringLiteral("Save bias file"), QStringLiteral("Bias 파일 저장")),
        QStringLiteral("camera.bias"),
        Tr(QStringLiteral("Metavision bias (*.bias);;All Files (*)"), QStringLiteral("Metavision bias (*.bias);;모든 파일 (*)")));

    if (path.isEmpty())
    {
        return;
    }

    // 확장자를 안 붙였으면 .bias를 붙여 준다.
    if (!path.endsWith(QStringLiteral(".bias"), Qt::CaseInsensitive))
    {
        path += QStringLiteral(".bias");
    }

    if (m_stream.SaveBiasesToFile(ToUtf8(path)))
    {
        AppendLog(QStringLiteral("Saved bias file: %1").arg(path));
    }
    else
    {
        AppendLog(QStringLiteral("Failed to save bias file: %1").arg(path));
    }
}

void MainWindow::onLoadBiasClicked()
{
    if (!m_biasConnected)
    {
        return;
    }

    const QString path = QFileDialog::getOpenFileName(
        this,
        Tr(QStringLiteral("Load bias file"), QStringLiteral("Bias 파일 불러오기")),
        QString(),
        Tr(QStringLiteral("Metavision bias (*.bias);;All Files (*)"), QStringLiteral("Metavision bias (*.bias);;모든 파일 (*)")));

    if (path.isEmpty())
    {
        return;
    }

    if (m_stream.LoadBiasesFromFile(ToUtf8(path)))
    {
        // 파일 값이 카메라에 이미 적용됐으니, 기억 값을 덮어쓰지 말고 카메라 현재 값을 그대로
        // 슬라이더에 반영한다(applySaved=false). 이렇게 하면 로드한 값이 기억 값이 되어 이후
        // Start/Stop에도 유지된다.
        PopulateBiasControls(/*applySaved=*/false);
        AppendLog(QStringLiteral("Loaded bias file: %1").arg(path));
    }
    else
    {
        AppendLog(QStringLiteral("Failed to load bias file: %1").arg(path));
    }
}

void MainWindow::onSourceModeToggled(bool liveChecked)
{
    if (liveChecked)
    {
        // 라이브로 전환하기 직전, 박스에 보이던 RAW 경로를 기억해 둔다(라이브 동안에는 카메라
        // 식별자를 대신 표시하므로 박스 내용이 덮어써짐).
        m_rawFilePath = m_editRawPath->text();
    }
    UpdateSourceBox();
}

QString MainWindow::FormatCameraIdentifier() const
{
    // 라이브 카메라로 실제 연결되어 있을 때만 식별자를 만들 수 있다.
    if (!(m_running && m_liveMode))
    {
        return QString();
    }

    const eventcore::CameraInfo info = m_stream.GetCameraInfo();

    const QString serial = QString::fromStdString(info.serialNumber);

    // 시리얼 라벨은 UI 문구라 언어 설정을 따르고, 값 자체는 하드웨어가 보고한 그대로 둔다.
    QString id = serial.isEmpty()
        ? Tr(QStringLiteral("(serial number unavailable)"), QStringLiteral("(시리얼 번호 없음)"))
        : Tr(QStringLiteral("Serial: %1"), QStringLiteral("시리얼: %1")).arg(serial);

    QStringList extras;
    if (!info.integrator.empty())
    {
        extras << QString::fromStdString(info.integrator);
    }
    if (!info.generationName.empty())
    {
        extras << QStringLiteral("Gen %1").arg(QString::fromStdString(info.generationName));
    }
    if (!extras.isEmpty())
    {
        id += QStringLiteral(" (%1)").arg(extras.join(QStringLiteral(", ")));
    }

    return id;
}

void MainWindow::UpdateSourceBox()
{
    const bool live = m_radioLive->isChecked();

    if (live)
    {
        // Live 모드: 사용자가 경로를 입력할 대상이 아니라 카메라 정보를 보여주는 자리이므로
        // 읽기 전용 + Browse 비활성화. 연결(Start)되면 식별자, 아니면 안내 문구만.
        m_editRawPath->setReadOnly(true);
        m_btnBrowseRaw->setEnabled(false);
        m_editRawPath->setText(FormatCameraIdentifier());
        m_editRawPath->setPlaceholderText(Tr(
            QStringLiteral("Camera identifier appears here once connected (press Start)"),
            QStringLiteral("연결되면 카메라 식별자가 여기에 표시됩니다 (Start 누르기)")));
    }
    else
    {
        m_editRawPath->setReadOnly(false);
        m_btnBrowseRaw->setEnabled(true);
        m_editRawPath->setText(m_rawFilePath);
        m_editRawPath->setPlaceholderText(Tr(
            QStringLiteral("Select a RAW file..."),
            QStringLiteral("RAW 파일을 선택하세요...")));
    }
}

void MainWindow::onBrowseOutputClicked()
{
    const QString dir = QFileDialog::getExistingDirectory(this, Tr(QStringLiteral("Select output folder"), QStringLiteral("출력 폴더 선택")));

    if (!dir.isEmpty())
    {
        m_editOutputDir->setText(dir);
    }
}

void MainWindow::onShowAboutVersion()
{
    // 정식 버전 번호 체계가 아직 없어서, 실제로 검증 가능한 값인 빌드 시점의 git 커밋 해시와
    // 날짜를 대신 보여준다(EventProcessing.DiagQt/CMakeLists.txt에서 컴파일 시 주입).
    const QString text = Tr(QStringLiteral("Build: %1 (%2)"), QStringLiteral("빌드: %1 (%2)"))
        .arg(QStringLiteral(EVENTCORE_GIT_COMMIT_HASH))
        .arg(QStringLiteral(EVENTCORE_BUILD_DATE));

    QMessageBox::information(this, Tr(QStringLiteral("Version"), QStringLiteral("버전")), text);
}

void MainWindow::onShowAboutLicense()
{
    // 이 블록은 의도적으로 언어 설정과 무관하게 항상 영어 원문 그대로 보여준다(로그와 같은 이유 -
    // 법적/연락처 정보라 의역하지 않음). 정식 라이선스가 아직 지정되지 않았고 저장소에 LICENSE
    // 파일이 없으므로, 없는 사실(라이선스 종류, 웹사이트 등)을 지어내는 대신 실제로 확인 가능한
    // 내용만 채운다: 번들된 서드파티 SDK의 실제 라이선스 파일 경로, 실제 GitHub 저장소 주소 등.
    //
    // QMessageBox 대신 QTextBrowser를 쓴다: setOpenExternalLinks(true)가 공개 API라 Website/Bug
    // Report/Email 링크를 실제로 클릭해서 브라우저/메일 클라이언트로 이동시킬 수 있다(QMessageBox로
    // 이걸 하려면 내부 전용 객체 이름("qt_msgbox_label")에 findChild로 접근해야 해서 더 불안정하다).
    const QString html = QStringLiteral(
        "<pre style=\"font-family:monospace;\">"
        "======================================================================\n"
        " PRODUCT NAME : Event Camera Processor\n"
        " VERSION      : Build %1 (%2)\n"
        " COPYRIGHT    : Copyright (c) %3 HyeBin Kim, Graduate School of\n"
        "                Engineering Practice, Seoul National University.\n"
        "                All rights reserved.\n"
        "======================================================================\n"
        "\n"
        " LICENSING TERMS :\n"
        " No open-source license has been assigned to this software yet\n"
        " (this repository does not currently contain a LICENSE file). All\n"
        " rights are reserved by the copyright holder above unless otherwise\n"
        " agreed in writing.\n"
        "\n"
        " THIRD-PARTY LICENSES :\n"
        " This application uses the following third-party components:\n"
        "   - Prophesee Metavision SDK\n"
        "     see Prophesee-window|Prophesee-linux/share/metavision/licensing/LICENSE_OPEN\n"
        "   - HDF5 (ECF codec, bundled with the Metavision SDK)\n"
        "     see Prophesee-window|Prophesee-linux/share/hdf5_ecf/LICENSE\n"
        "   - OpenCV 4.4.x (bundled under ocv440/)\n"
        "     BSD 3-Clause License (per OpenCV's own release notes; no\n"
        "     LICENSE file is bundled in ocv440/ to check directly)\n"
        "   - Qt Widgets (not bundled; found on your system via CMake)\n"
        "     LGPLv3 / GPLv3, or commercial, depending on your Qt install\n"
        "\n"
        " CONTACT / SUPPORT :\n"
        " - Email      : <a href=\"mailto:dev5igner@snu.ac.kr\">dev5igner@snu.ac.kr</a>\n"
        " - Tel        : +82-010-2008-2026\n"
        " - Address    : 1 Gwanak-ro, Gwanak-gu, Seoul, Republic of Korea\n"
        " - Website    : <a href=\"https://github.com/Chloe-Hyebin-Kim/EventCameraProcessing\">"
        "https://github.com/Chloe-Hyebin-Kim/EventCameraProcessing</a>\n"
        " - Bug Report : <a href=\"https://github.com/Chloe-Hyebin-Kim/EventCameraProcessing/issues\">"
        "https://github.com/Chloe-Hyebin-Kim/EventCameraProcessing/issues</a>\n"
        "======================================================================"
        "</pre>")
        .arg(QStringLiteral(EVENTCORE_GIT_COMMIT_HASH))
        .arg(QStringLiteral(EVENTCORE_BUILD_DATE))
        .arg(QDate::currentDate().year());

    QDialog dialog(this);
    dialog.setWindowTitle(Tr(QStringLiteral("License"), QStringLiteral("라이센스")));

    auto* browser = new QTextBrowser(&dialog);
    browser->setOpenExternalLinks(true);
    browser->setHtml(html);

    auto* buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok, &dialog);
    connect(buttonBox, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);

    auto* layout = new QVBoxLayout(&dialog);
    layout->addWidget(browser);
    layout->addWidget(buttonBox);

    dialog.resize(600, 480);
    dialog.exec();
}

void MainWindow::onSliderMoved(int value)
{
    // 드래그 중에는 미리보기로 시간만 갱신하고, 실제 탐색은 손을 뗄 때(onSliderReleased) 한다.
    UpdateTimeLabel(SliderValueToTimestamp(value));
}

void MainWindow::onSliderReleased()
{
    if (!m_running || !m_seekRangeKnown)
    {
        return;
    }

    SeekTo(SliderValueToTimestamp(m_sliderPosition->value()));
}

void MainWindow::HandleFrameOnWorker(const EventProcessingResult& result, const std::vector<Event>& events, lli startUs, lli endUs)
{
    WorkerUiUpdate upd;
    upd.windowStartUs = startUs;

    std::lock_guard<std::mutex> lock(m_procMutex);

    // ---- Calibration Mode: 원본 event 누적 + (가벼운) 검출/오버레이. 샷/볼/녹화 경로는 실행하지 않음. ----
    if (m_calibrationMode.load())
    {
        if (!m_calibBuilder)
        {
            RebuildCalibBuilderLocked();
        }
        if (m_calibBuilder && m_calibBuilder->AddEvents(events, startUs, endUs))
        {
            const cv::Mat& gray = m_calibBuilder->Image();
            if (!gray.empty())
            {
                cv::Mat bgr;
                cv::cvtColor(gray, bgr, cv::COLOR_GRAY2BGR);

                const eventcore::CheckerboardConfig cb = m_cbConfigSnapshot;
                // 움직이는 보드의 경계 띠로 칸을 재구성해 먼저 찾고, 실패하면 polarity 이미지(깜빡이는 패턴 등)에서 찾는다.
                const cv::Mat& countImage = m_calibBuilder->EventCountImage();
                const eventcore::CheckerboardDetection det =
                    eventcore::CheckerboardDetector::DetectEventImages(gray, countImage, cb, /*thorough=*/false);
                eventcore::CheckerboardDetector::DrawCorners(bgr, cb, det);

                // 수동 Capture를 위한 캐시(성공 여부 무관, Capture 시 found 확인).
                m_lastCalibDetection = det;
                m_lastCalibConfig = cb;
                m_lastCalibFrameUs = startUs;
                m_lastCalibImage = gray.clone();
                m_lastCalibCountImage = countImage.clone();
                m_haveLastCalibDetection = true;

                ++m_calibImageCount;
                const double accumMs = static_cast<double>(m_calibBuilder->Config().accumulationUs) / 1000.0;
                const int expected = cb.innerCornerRows * cb.innerCornerCols;
                upd.hasCalibStatus = true;
                upd.calibStatus = det.found
                    ? Tr(QStringLiteral("Detected: YES (%1/%2 corners, %5) - image #%3 (Δt=%4 ms)"),
                         QStringLiteral("검출: 성공 (코너 %1/%2, %5) - 이미지 #%3 (Δt=%4 ms)"))
                        .arg(static_cast<int>(det.corners.size())).arg(expected).arg(m_calibImageCount).arg(accumMs, 0, 'f', 0)
                        .arg(det.fromEdgeReconstruction
                                 ? Tr(QStringLiteral("edge reconstruction"), QStringLiteral("경계 재구성"))
                                 : Tr(QStringLiteral("polarity image"), QStringLiteral("극성 이미지")))
                    : Tr(QStringLiteral("Detected: NO - image #%1 (Δt=%2 ms)"),
                         QStringLiteral("검출: 실패 - 이미지 #%1 (Δt=%2 ms)"))
                        .arg(m_calibImageCount).arg(accumMs, 0, 'f', 0);

                upd.hasFrame = true;
                upd.frame = std::move(bgr);
                PostUiUpdate(std::move(upd));
            }
        }
        return;  // calibration 모드에서는 여기서 끝.
    }

    // ---- 일반 모드: preview + 샷 트리거 + (자동/수동) 녹화. 모두 워커 스레드에서 수행. ----
    if (result.debugImage.empty())
    {
        return;
    }

    // result는 콜백이 반환되면 파괴되므로, UI로 넘길/버퍼링할 프레임은 반드시 clone한다.
    upd.hasFrame = true;
    upd.frame = result.debugImage.clone();

    // pre-roll/녹화용 메시지(프레임은 위 clone과 데이터 공유; cv::Mat 참조 카운트로 안전).
    auto msg = std::make_shared<FrameMessage>();
    msg->frame = upd.frame;
    msg->ball = result.ball;
    msg->windowStartUs = startUs;
    msg->windowEndUs = endUs;

    if (m_processingPaused.load())
    {
        // Live pause: 화면(끼어든 상황)은 계속 보여주되 트리거/녹화만 건너뛴다.
        PostUiUpdate(std::move(upd));
        return;
    }

    if (m_manualRecording)
    {
        SaveManualFrame(msg->frame);
    }

    const ShotUpdateResult su = m_trigger.Update(result.ball, startUs);
    upd.hasShotState = true;
    upd.shotState = su.state;

    if (su.state != m_lastLoggedState)
    {
        upd.logs << QStringLiteral("State: %1 -> %2")
            .arg(FormatShotState(m_lastLoggedState))
            .arg(FormatShotState(su.state));
        m_lastLoggedState = su.state;
    }

    if (su.state != ShotState::Trajectory)
    {
        PushPreRollFrame(msg);
    }

    if (su.justTriggered)
    {
        StartCaptureSave();
        FlushPreRollBuffer(m_trigger.TriggerTimeUs(), upd);
    }

    if (su.state == ShotState::Trajectory)
    {
        SaveCaptureFrame(msg->frame);
    }

    if (su.justFinishedTrajectory)
    {
        upd.logs << QStringLiteral("Trajectory capture finished: %1 frame(s) saved to %2")
            .arg(m_captureFrameIndex)
            .arg(m_currentCaptureDir);
        FinishCaptureSave();
    }

    PostUiUpdate(std::move(upd));
}

void MainWindow::PostUiUpdate(WorkerUiUpdate&& update)
{
    // 표시에 반영할 게 없으면(예: calibration에서 아직 이미지 미완성) 아무것도 하지 않는다.
    if (!update.hasFrame && !update.hasShotState && !update.hasCalibStatus && update.logs.isEmpty())
    {
        return;
    }

    bool needPost = false;
    {
        std::lock_guard<std::mutex> lock(m_uiMutex);

        // 프레임/상태/calib 상태는 최신 것만 의미가 있어 덮어쓴다(coalesce). 로그는 유실 금지라 누적.
        if (update.hasFrame)
        {
            m_pendingUi.hasFrame = true;
            m_pendingUi.frame = std::move(update.frame);
            m_pendingUi.windowStartUs = update.windowStartUs;
        }
        if (update.hasShotState)
        {
            m_pendingUi.hasShotState = true;
            m_pendingUi.shotState = update.shotState;
        }
        if (update.hasCalibStatus)
        {
            m_pendingUi.hasCalibStatus = true;
            m_pendingUi.calibStatus = std::move(update.calibStatus);
        }
        if (!update.logs.isEmpty())
        {
            m_pendingUi.logs += update.logs;
        }

        if (!m_uiPosted)
        {
            m_uiPosted = true;
            needPost = true;
        }
    }

    // 이미 예약된 호출이 없을 때만 1건 예약한다 -> UI 큐가 쌓이지 않는다(coalescing).
    if (needPost)
    {
        QMetaObject::invokeMethod(this, [this]() { ApplyPendingUi(); }, Qt::QueuedConnection);
    }
}

void MainWindow::ApplyPendingUi()
{
    WorkerUiUpdate upd;
    {
        std::lock_guard<std::mutex> lock(m_uiMutex);
        upd = std::move(m_pendingUi);
        m_pendingUi = WorkerUiUpdate{};
        m_uiPosted = false;
    }

    // 로그는 항상 반영(스트림이 멈춘 뒤 도착한 마지막 로그도 표시).
    for (const QString& line : upd.logs)
    {
        AppendLog(line);
    }

    // 스트림이 이미 멈춘 뒤 늦게 도착한 업데이트면 화면/상태는 갱신하지 않는다(검은 화면 유지).
    if (m_runState == RunState::Idle)
    {
        return;
    }

    if (upd.hasShotState)
    {
        UpdateStateLabel(upd.shotState);
    }
    if (upd.hasCalibStatus)
    {
        m_labelCalibStatus->setText(upd.calibStatus);
    }

    if (upd.hasFrame && !upd.frame.empty())
    {
        m_gotFirstFrame = true;

        // 사용자가 슬라이더를 드래그하는 중에는 재생 위치가 그 값을 덮어쓰지 않도록 한다.
        if (m_seekRangeKnown && !m_sliderPosition->isSliderDown())
        {
            m_sliderPosition->blockSignals(true);
            m_sliderPosition->setValue(TimestampToSliderValue(upd.windowStartUs));
            m_sliderPosition->blockSignals(false);
        }
        UpdateTimeLabel(upd.windowStartUs);

        DrawFrame(upd.frame);
    }
}

void MainWindow::RebuildCalibBuilderLocked()
{
    // 호출자가 m_procMutex를 이미 쥐고 있다고 가정한다. UI 위젯을 만지지 않고 snapshot만 읽으므로
    // 워커 스레드에서도 안전하다.
    eventcore::CalibrationImageConfig cfg;
    cfg.accumulationUs = m_accumUsSnapshot > 0 ? m_accumUsSnapshot : 50000;

    // 스트림이 열려 있으면 실제 센서 해상도를, 아니면 IMX636 기본 해상도(WIDTH/HEIGHT)를 쓴다.
    const int w = m_stream.Width() > 0 ? m_stream.Width() : WIDTH;
    const int h = m_stream.Height() > 0 ? m_stream.Height() : HEIGHT;

    m_calibBuilder = std::make_unique<eventcore::CalibrationImageBuilder>(cfg, w, h);
    m_calibImageCount = 0;
}

void MainWindow::SnapshotCalibConfigFromUi()
{
    // UI 스레드에서만 호출된다(위젯 접근). snapshot은 m_procMutex로 보호해 워커가 안전하게 읽게 한다.
    const eventcore::CheckerboardConfig cb = ReadCheckerboardConfigFromUI();

    double ms = m_editAccumMs ? m_editAccumMs->text().toDouble() : 50.0;
    if (ms <= 0.0)
    {
        ms = 50.0;
    }
    const lli accumUs = static_cast<lli>(ms * 1000.0);

    std::lock_guard<std::mutex> lock(m_procMutex);
    m_cbConfigSnapshot = cb;
    m_accumUsSnapshot = accumUs;
}

eventcore::CheckerboardConfig MainWindow::ReadCheckerboardConfigFromUI() const
{
    eventcore::CheckerboardConfig cfg;
    cfg.innerCornerRows = std::max(2, m_editCbRows->text().toInt());
    cfg.innerCornerCols = std::max(2, m_editCbCols->text().toInt());

    const double sq = m_editCbSquareMm->text().toDouble();
    cfg.squareSizeMm = sq > 0.0 ? sq : 35.0;

    return cfg;
}

void MainWindow::onCaptureSampleClicked()
{
    // 캐시는 워커 스레드가 채우므로 m_procMutex로 보호해 스냅샷을 복사한 뒤 락을 놓고 처리한다.
    bool have = false;
    eventcore::CheckerboardDetection cached;
    eventcore::CheckerboardConfig cfg;
    cv::Mat imageCopy;
    cv::Mat countCopy;
    lli frameUs = 0;
    {
        std::lock_guard<std::mutex> lock(m_procMutex);
        have = m_haveLastCalibDetection;
        cached = m_lastCalibDetection;
        cfg = m_lastCalibConfig;
        frameUs = m_lastCalibFrameUs;
        if (!m_lastCalibImage.empty())
        {
            imageCopy = m_lastCalibImage.clone();
        }
        if (!m_lastCalibCountImage.empty())
        {
            countCopy = m_lastCalibCountImage.clone();
        }
    }

    if (!have)
    {
        AppendLog(QStringLiteral("Capture failed: no calibration image yet"));
        return;
    }

    // 저장 시에는 정밀(thorough) 검출을 한 번 수행해 최상의 코너를 얻는다(라이브 경로는 빠른 검출만 함).
    eventcore::CheckerboardDetection det = cached;
    cv::Mat detectionImage;  // 실제로 코너를 찾은 이미지(경계 재구성 시 재구성 이미지). 저장용.
    if (!imageCopy.empty())
    {
        cv::Mat thoroughImage;
        const eventcore::CheckerboardDetection thorough =
            eventcore::CheckerboardDetector::DetectEventImages(imageCopy, countCopy, cfg, /*thorough=*/true,
                                                               &thoroughImage);
        if (thorough.found)
        {
            det = thorough;
            detectionImage = thoroughImage;
        }
    }

    if (!det.found)
    {
        AppendLog(QStringLiteral("Capture failed: no checkerboard detected in the current image"));
        return;
    }

    const cv::Size imageSize = imageCopy.empty()
        ? cv::Size(m_stream.Width(), m_stream.Height())
        : imageCopy.size();
    const bool ok = m_calibSamples.AddSample(cfg, det, frameUs, imageSize);
    if (!ok)
    {
        // 가장 흔한 실패 원인: 이미 수집된 샘플과 체커보드 설정(rows/cols/square)이 달라짐.
        AppendLog(QStringLiteral("Capture failed: checkerboard settings differ from collected samples "
                                 "(press Clear first), or detection was invalid"));
        return;
    }

    AppendLog(QStringLiteral("Captured sample #%1 (%2 corners, %4) at t=%3 us")
        .arg(m_calibSamples.Count())
        .arg(det.corners.size())
        .arg(frameUs)
        .arg(det.fromEdgeReconstruction ? QStringLiteral("edge reconstruction") : QStringLiteral("polarity image")));

    // 샘플은 calibration 계산용으로 메모리에 보관되지만, 확인/재현을 위해 이미지도 output에 저장한다.
    SaveCalibrationSampleImages(imageCopy, detectionImage, cfg, det);
    UpdateCalibrationSampleUi();
}

void MainWindow::SaveCalibrationSampleImages(const cv::Mat& polarityImage, const cv::Mat& detectionImage,
                                             const eventcore::CheckerboardConfig& cfg,
                                             const eventcore::CheckerboardDetection& det)
{
    // m_outputDir은 Start 때 채워진다. 혹시 비어 있으면 UI 입력값을 쓴다.
    QString outDir = m_outputDir.isEmpty() ? m_editOutputDir->text() : m_outputDir;
    if (outDir.isEmpty())
    {
        outDir = QStringLiteral("./output");
    }

    if (m_calibSampleDir.isEmpty())
    {
        m_calibSampleDir = QStringLiteral("%1/calibration_%2")
            .arg(outDir)
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
    }

    std::error_code ec;
    fs::create_directories(ToNativePath(m_calibSampleDir), ec);
    if (ec)
    {
        AppendLog(QStringLiteral("Sample image save failed: cannot create folder %1 (%2)")
            .arg(QDir(m_calibSampleDir).absolutePath())
            .arg(QString::fromStdString(ec.message())));
        m_calibSampleFiles.emplace_back();  // m_calibSamples와 인덱스를 맞춘다.
        return;
    }

    const int index = static_cast<int>(m_calibSamples.Count());  // 방금 추가된 샘플 번호(1부터)
    const QString prefix = QStringLiteral("%1/sample_%2")
        .arg(m_calibSampleDir)
        .arg(index, 3, 10, QChar('0'));

    QStringList written;
    bool allOk = true;
    auto writeImage = [&](const QString& path, const cv::Mat& img)
    {
        if (img.empty())
        {
            return;
        }
        bool ok = false;
        try
        {
            ok = cv::imwrite(ToNativePath(path).string(), img);
        }
        catch (const cv::Exception&)
        {
            ok = false;
        }
        if (ok)
        {
            written << path;
        }
        else
        {
            allOk = false;
        }
    };

    // 1) 원본 polarity 누적 이미지, 2) 실제 검출에 쓴 이미지(경계 재구성일 때만 다름),
    // 3) 검출 이미지 위에 코너(무지개색 선)를 그린 오버레이.
    writeImage(prefix + QStringLiteral("_image.png"), polarityImage);
    const cv::Mat& baseForOverlay = detectionImage.empty() ? polarityImage : detectionImage;
    if (det.fromEdgeReconstruction && !detectionImage.empty())
    {
        writeImage(prefix + QStringLiteral("_reconstructed.png"), detectionImage);
    }
    if (!baseForOverlay.empty())
    {
        cv::Mat overlay;
        if (baseForOverlay.channels() == 1)
        {
            cv::cvtColor(baseForOverlay, overlay, cv::COLOR_GRAY2BGR);
        }
        else
        {
            overlay = baseForOverlay.clone();
        }
        eventcore::CheckerboardDetector::DrawCorners(overlay, cfg, det);
        writeImage(prefix + QStringLiteral("_corners.png"), overlay);
    }

    m_calibSampleFiles.push_back(written);

    if (allOk && !written.isEmpty())
    {
        AppendLog(QStringLiteral("  saved %1 image(s): %2_*.png")
            .arg(written.size())
            .arg(QDir(prefix).absolutePath()));
    }
    else
    {
        AppendLog(QStringLiteral("  sample image save failed (wrote %1 file(s)) in %2")
            .arg(written.size())
            .arg(QDir(m_calibSampleDir).absolutePath()));
    }
}

void MainWindow::onRemoveLastSampleClicked()
{
    if (m_calibSamples.RemoveLast())
    {
        // 저장해 둔 해당 샘플 이미지도 지워 폴더 내용과 수집 샘플을 일치시킨다.
        if (!m_calibSampleFiles.empty())
        {
            for (const QString& f : m_calibSampleFiles.back())
            {
                QFile::remove(f);
            }
            m_calibSampleFiles.pop_back();
        }
        AppendLog(QStringLiteral("Removed last sample (remaining: %1)").arg(m_calibSamples.Count()));
    }
    UpdateCalibrationSampleUi();
}

void MainWindow::onClearSamplesClicked()
{
    m_calibSamples.Clear();
    // 이미 저장된 이미지 파일은 남겨 두고, 다음 Capture부터 새 폴더를 쓴다.
    m_calibSampleFiles.clear();
    m_calibSampleDir.clear();
    AppendLog(QStringLiteral("Cleared all calibration samples (saved images are kept on disk)"));
    UpdateCalibrationSampleUi();
}

void MainWindow::onRunCalibrationClicked()
{
    // m_calibSamples는 UI 스레드 전용이므로 락 없이 읽어도 된다.
    if (m_calibSamples.Count() < 3)
    {
        AppendLog(QStringLiteral("Calibration needs at least 3 samples (have %1)")
            .arg(m_calibSamples.Count()));
        return;
    }

    AppendLog(QStringLiteral("Running intrinsic calibration on %1 observation(s)...")
        .arg(m_calibSamples.Count()));

    const eventcore::CalibrationResult result = eventcore::CameraCalibrator::Calibrate(
        m_calibSamples.Observations(), m_calibSamples.ImageSize(), m_calibSamples.Config());

    if (!result.success)
    {
        AppendLog(QStringLiteral("Calibration failed: %1")
            .arg(QString::fromStdString(result.message)));
        return;
    }

    m_lastCalibResult = result;  // Phase 5(검증)/Phase 6(저장)에서 사용.

    // 결과를 샘플 이미지 폴더(없으면 output 폴더)에 자동 저장한다. Save Calibration...으로 다른 위치에도 저장 가능.
    {
        QString dir = m_calibSampleDir;
        if (dir.isEmpty())
        {
            dir = m_outputDir.isEmpty() ? m_editOutputDir->text() : m_outputDir;
        }
        if (dir.isEmpty())
        {
            dir = QStringLiteral("./output");
        }
        std::error_code ec;
        fs::create_directories(ToNativePath(dir), ec);
        const QString autoPath = QStringLiteral("%1/calibration_%2.yml")
            .arg(dir)
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
        std::string err;
        if (eventcore::CalibrationIO::Save(ToNativePath(autoPath).string(), result, &err))
        {
            AppendLog(QStringLiteral("Calibration auto-saved: %1").arg(QDir(autoPath).absolutePath()));
        }
        else
        {
            AppendLog(QStringLiteral("Calibration auto-save failed: %1").arg(QString::fromStdString(err)));
        }
    }

    // 결과를 로그에 사람이 읽을 수 있게 남긴다. fx/fy/cx/cy는 픽셀, RMS는 픽셀 단위.
    AppendLog(QStringLiteral("Calibration OK (%1x%2, %3 views)")
        .arg(result.imageWidth).arg(result.imageHeight).arg(result.numObservations));
    AppendLog(QStringLiteral("  fx=%1  fy=%2  cx=%3  cy=%4")
        .arg(result.fx(), 0, 'f', 3)
        .arg(result.fy(), 0, 'f', 3)
        .arg(result.cx(), 0, 'f', 3)
        .arg(result.cy(), 0, 'f', 3));
    AppendLog(QStringLiteral("  dist k1=%1 k2=%2 p1=%3 p2=%4 k3=%5")
        .arg(result.dist(0), 0, 'f', 5)
        .arg(result.dist(1), 0, 'f', 5)
        .arg(result.dist(2), 0, 'f', 5)
        .arg(result.dist(3), 0, 'f', 5)
        .arg(result.dist(4), 0, 'f', 5));
    AppendLog(QStringLiteral("  RMS reprojection error = %1 px")
        .arg(result.rmsReprojectionError, 0, 'f', 4));

    // per-view(observation별) 재투영 오차 - 어느 pose가 유독 나쁜지 확인용(자동 제거하지 않음).
    if (!result.perViewErrors.empty())
    {
        double worst = -1.0;
        int worstIndex = -1;
        double sumErr = 0.0;
        for (size_t i = 0; i < result.perViewErrors.size(); ++i)
        {
            const double e = result.perViewErrors[i];
            sumErr += e;
            if (e > worst)
            {
                worst = e;
                worstIndex = static_cast<int>(i);
            }
        }
        const double meanErr = sumErr / static_cast<double>(result.perViewErrors.size());

        AppendLog(QStringLiteral("  per-view error: mean %1 px, worst %2 px (view #%3)")
            .arg(meanErr, 0, 'f', 4)
            .arg(worst, 0, 'f', 4)
            .arg(worstIndex));

        const int cornersPerView = result.checkerboard.innerCornerRows * result.checkerboard.innerCornerCols;
        for (size_t i = 0; i < result.perViewErrors.size(); ++i)
        {
            const lli ts = (i < result.viewTimestamps.size()) ? result.viewTimestamps[i] : 0;
            AppendLog(QStringLiteral("    view #%1: %2 px  (%3 corners, t=%4 us)")
                .arg(static_cast<int>(i))
                .arg(result.perViewErrors[i], 0, 'f', 4)
                .arg(cornersPerView)
                .arg(ts));
        }
    }

    m_labelCalibStatus->setText(Tr(
        QStringLiteral("Calibrated: RMS %1 px (%2 views)"),
        QStringLiteral("캘리브레이션 완료: RMS %1 px (%2 장)"))
        .arg(result.rmsReprojectionError, 0, 'f', 3)
        .arg(result.numObservations));

    UpdateCalibrationSampleUi();  // Save 버튼 활성화 반영
}

void MainWindow::onSaveCalibrationClicked()
{
    if (!m_lastCalibResult.success)
    {
        AppendLog(QStringLiteral("Nothing to save: run calibration first"));
        return;
    }

    const QString defaultName = QStringLiteral("%1/calibration_%2.yml")
        .arg(QDir(!m_calibSampleDir.isEmpty() ? m_calibSampleDir
                  : (m_outputDir.isEmpty() ? m_editOutputDir->text() : m_outputDir)).absolutePath())
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));

    const QString path = QFileDialog::getSaveFileName(
        this,
        Tr(QStringLiteral("Save Calibration"), QStringLiteral("캘리브레이션 저장")),
        defaultName,
        Tr(QStringLiteral("Calibration files (*.yml *.yaml *.xml)"),
           QStringLiteral("캘리브레이션 파일 (*.yml *.yaml *.xml)")));

    if (path.isEmpty())
    {
        return;  // 사용자가 취소.
    }

    // OpenCV FileStorage는 native 인코딩 경로를 쓰므로 cv::imwrite와 동일하게 변환해 넘긴다.
    std::string err;
    const bool ok = eventcore::CalibrationIO::Save(ToNativePath(path).string(), m_lastCalibResult, &err);
    if (ok)
    {
        AppendLog(QStringLiteral("Calibration saved: %1").arg(path));
    }
    else
    {
        AppendLog(QStringLiteral("Save failed: %1").arg(QString::fromStdString(err)));
    }
}

void MainWindow::onLoadCalibrationClicked()
{
    const QString path = QFileDialog::getOpenFileName(
        this,
        Tr(QStringLiteral("Load Calibration"), QStringLiteral("캘리브레이션 불러오기")),
        !m_calibSampleDir.isEmpty() ? QDir(m_calibSampleDir).absolutePath()
            : QDir(m_outputDir.isEmpty() ? m_editOutputDir->text() : m_outputDir).absolutePath(),
        Tr(QStringLiteral("Calibration files (*.yml *.yaml *.xml)"),
           QStringLiteral("캘리브레이션 파일 (*.yml *.yaml *.xml)")));

    if (path.isEmpty())
    {
        return;
    }

    eventcore::CalibrationResult loaded;
    std::string err;
    const bool ok = eventcore::CalibrationIO::Load(ToNativePath(path).string(), loaded, &err);
    if (!ok)
    {
        AppendLog(QStringLiteral("Load failed: %1").arg(QString::fromStdString(err)));
        return;
    }

    m_lastCalibResult = loaded;

    AppendLog(QStringLiteral("Calibration loaded: %1").arg(path));
    AppendLog(QStringLiteral("  %1x%2  fx=%3 fy=%4 cx=%5 cy=%6  RMS=%7 px  (%8 views)")
        .arg(loaded.imageWidth).arg(loaded.imageHeight)
        .arg(loaded.fx(), 0, 'f', 3).arg(loaded.fy(), 0, 'f', 3)
        .arg(loaded.cx(), 0, 'f', 3).arg(loaded.cy(), 0, 'f', 3)
        .arg(loaded.rmsReprojectionError, 0, 'f', 4)
        .arg(loaded.numObservations));

    m_labelCalibStatus->setText(Tr(
        QStringLiteral("Loaded: RMS %1 px (%2 views)"),
        QStringLiteral("불러옴: RMS %1 px (%2 장)"))
        .arg(loaded.rmsReprojectionError, 0, 'f', 3)
        .arg(loaded.numObservations));

    UpdateCalibrationSampleUi();  // Save 버튼 활성화 반영
}

void MainWindow::UpdateCalibrationSampleUi()
{
    const size_t count = m_calibSamples.Count();

    if (m_labelSamples)
    {
        m_labelSamples->setText(Tr(QStringLiteral("Samples: %1"), QStringLiteral("샘플: %1"))
            .arg(static_cast<int>(count)));
    }

    // Capture는 calibration 모드일 때만, Remove/Clear는 샘플이 있을 때만 활성화.
    const bool calibOn = m_calibrationMode.load();
    if (m_btnCaptureSample)
    {
        m_btnCaptureSample->setEnabled(calibOn);
    }
    if (m_btnRemoveLastSample)
    {
        m_btnRemoveLastSample->setEnabled(count > 0);
    }
    if (m_btnClearSamples)
    {
        m_btnClearSamples->setEnabled(count > 0);
    }
    if (m_btnRunCalibration)
    {
        // 평면 패턴 calibration의 기술적 최소는 3장(CameraCalibrator와 동일 기준).
        m_btnRunCalibration->setEnabled(count >= 3);
    }
    // Save는 계산된 결과가 있을 때만, Load는 언제나 가능.
    if (m_btnSaveCalibration)
    {
        m_btnSaveCalibration->setEnabled(m_lastCalibResult.success);
    }
    if (m_btnLoadCalibration)
    {
        m_btnLoadCalibration->setEnabled(true);
    }
}

void MainWindow::onCalibrationModeToggled(bool checked)
{
    m_calibrationMode.store(checked);

    // 재생 중에도 즉시 반영된다: calibration 중에는 워커 스레드의 볼 검출을 끄고, 해제하면 다시 켠다.
    m_stream.SetBallDetectionEnabled(!checked);

    if (checked)
    {
        // UI 위젯에서 설정을 snapshot한 뒤(락 밖), 실행 중이면 락을 쥐고 빌더를 새로 만든다.
        SnapshotCalibConfigFromUi();
        if (m_runState != RunState::Idle)
        {
            std::lock_guard<std::mutex> lock(m_procMutex);
            RebuildCalibBuilderLocked();
        }
        AppendLog(QStringLiteral("Calibration mode ON (accumulation %1 ms) - ball detection / shot trigger paused")
            .arg(m_editAccumMs->text()));
    }
    else
    {
        {
            std::lock_guard<std::mutex> lock(m_procMutex);
            m_calibBuilder.reset();
            m_haveLastCalibDetection = false;  // 캐시된 검출 결과 무효화(다음 Capture는 새 프레임을 요구)
        }
        m_labelCalibStatus->setText(Tr(QStringLiteral("Calibration image: -"),
                                       QStringLiteral("calibration 이미지: -")));
        AppendLog(QStringLiteral("Calibration mode OFF - ball detection / shot trigger resumed"));
    }

    // 수집된 샘플(m_calibSamples)은 유지하고, 버튼 활성화 상태만 모드에 맞게 갱신한다.
    UpdateCalibrationSampleUi();
}
