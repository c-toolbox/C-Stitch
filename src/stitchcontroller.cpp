/*
 * SPDX-FileCopyrightText:
 * 2026 Erik Sundén
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "stitchcontroller.h"

#include "stitchsettings.h"
#include "utils/imagesequenceutils.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QUuid>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QThread>
#include <QUrl>
#include <QVariantMap>

Q_LOGGING_CATEGORY(cjobClient, "cjob.client")

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace {

QString defaultOutputDirectory()
{
    const QString pictures = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    return QDir::toNativeSeparators(QDir(pictures.isEmpty() ? QDir::currentPath() : pictures).filePath(QStringLiteral("C-Stitch")));
}

QString defaultLeftOutputDirectory()
{
    return QDir::toNativeSeparators(QDir(defaultOutputDirectory()).filePath(QStringLiteral("stitched_left")));
}

QString defaultRightOutputDirectory()
{
    return QDir::toNativeSeparators(QDir(defaultOutputDirectory()).filePath(QStringLiteral("stitched_right")));
}

QString formatDuration(qint64 milliseconds)
{
    const qint64 totalSeconds = std::max<qint64>(0, milliseconds / 1000);
    const qint64 hours = totalSeconds / 3600;
    const qint64 minutes = (totalSeconds % 3600) / 60;
    const qint64 seconds = totalSeconds % 60;
    return QStringLiteral("%1:%2:%3")
        .arg(hours, 2, 10, QLatin1Char('0'))
        .arg(minutes, 2, 10, QLatin1Char('0'))
        .arg(seconds, 2, 10, QLatin1Char('0'));
}

int clampedRotation(int rotation)
{
    const int normalized = ((rotation % 360) + 360) % 360;
    if (normalized == 90 || normalized == 180 || normalized == 270) {
        return normalized;
    }
    return 0;
}

QString normalizedFormat(QString format)
{
    format = format.trimmed().toLower();
    if (format == QStringLiteral("jpg")) {
        return QStringLiteral("jpeg");
    }
    if (format != QStringLiteral("png") && format != QStringLiteral("jpeg") && format != QStringLiteral("tga")) {
        return QStringLiteral("png");
    }
    return format;
}

QString normalizedStereoEye(QString eye)
{
    eye = eye.trimmed().toLower();
    if (eye == QStringLiteral("left") || eye == QStringLiteral("right")) {
        return eye;
    }
    return QStringLiteral("both");
}

int normalizedCubemapThreadCount(int threadCount)
{
    const int clamped = std::clamp(threadCount, 4, 128);
    return std::max(4, (clamped / 4) * 4);
}

// Upper bound on the frames a custom list may expand to. The list is parsed on the UI thread
// (it feeds the command-line preview), so a typo like 0..100000000 must not stall it.
constexpr qsizetype MaxCustomFrames = 1000000;  // Must match MaxListedFrames in stitchnode.cpp

// Windows limits the whole command line to 32767 characters. A longer frame list than this is
// passed to the node in a file.
constexpr qsizetype MaxListArgumentLength = 8000;

QVector<int> parseCustomFrameList(const QString &text)
{
    static const QRegularExpression separators(QStringLiteral("[,;\\s]+"));
    QVector<int> frames;
    QSet<int> seen;
    auto add = [&frames, &seen](int frame) {
        if (frames.size() >= MaxCustomFrames) {
            return false;
        }
        if (!seen.contains(frame)) {
            seen.insert(frame);
            frames.push_back(frame);
        }
        return true;
    };

    const QStringList tokens = text.split(separators, Qt::SkipEmptyParts);
    for (const QString &rawToken : tokens) {
        const QString token = rawToken.trimmed();
        const qsizetype rangeIndex = token.indexOf(QStringLiteral(".."));
        if (rangeIndex > 0) {
            bool firstOk = false;
            bool lastOk = false;
            const int first = token.left(rangeIndex).toInt(&firstOk);
            const int last = token.mid(rangeIndex + 2).toInt(&lastOk);
            if (!firstOk || !lastOk) {
                continue;
            }
            const qint64 direction = last >= first ? 1 : -1;
            for (qint64 frame = first; frame != static_cast<qint64>(last) + direction; frame += direction) {
                if (!add(static_cast<int>(frame))) {
                    return frames;
                }
            }
            continue;
        }

        bool ok = false;
        const int frame = token.toInt(&ok);
        if (ok && !add(frame)) {
            return frames;
        }
    }
    return frames;
}

// Sorted, with runs of frames written as "first..last"
QString joinFrameList(QVector<int> frames)
{
    std::ranges::sort(frames);
    QStringList parts;
    for (qsizetype index = 0; index < frames.size();) {
        qsizetype end = index + 1;
        while (end < frames.size() && frames.at(end) == frames.at(end - 1) + 1) {
            ++end;
        }
        if (end - index >= 3) {
            parts << QStringLiteral("%1..%2").arg(frames.at(index)).arg(frames.at(end - 1));
            index = end;
        }
        else {
            parts << QString::number(frames.at(index++));
        }
    }
    return parts.join(QLatin1Char(','));
}

// The codes for the face in the folder names of a cubemap: left, right, top and bottom for the left
// eye, then the same for the right eye. Add a row to support another naming.
const QStringList CubemapFolderCodes[] = {
    { QStringLiteral("LL"), QStringLiteral("LR"), QStringLiteral("LT"), QStringLiteral("LB"),
      QStringLiteral("RL"), QStringLiteral("RR"), QStringLiteral("RT"), QStringLiteral("RB") },
    { QStringLiteral("LEFT_Left"), QStringLiteral("LEFT_Right"), QStringLiteral("LEFT_Top"), QStringLiteral("LEFT_Bottom"),
      QStringLiteral("RIGHT_Left"), QStringLiteral("RIGHT_Right"), QStringLiteral("RIGHT_Top"), QStringLiteral("RIGHT_Bottom") }
};

// A code must stand alone in the folder name ("LL", "cube_LL", "LL-v2"), so short codes like "LT" or
// "LL" don't match ordinary words such as "results" or "small"
QRegularExpression folderCodeExpression(const QString &code)
{
    return QRegularExpression(
        QStringLiteral("(?<![A-Za-z0-9])%1(?![A-Za-z0-9])").arg(QRegularExpression::escape(code)),
        QRegularExpression::CaseInsensitiveOption);
}

constexpr int ExitCodeFramesSkipped = 2;  // Node finished, but some frames could not be loaded or saved
constexpr qsizetype MaxLogLines = 5000;
constexpr qsizetype MaxRecentJobs = 30;
const QString RecentJobsFormat = QStringLiteral("c-stitch-recent-jobs");
constexpr int RecentJobsVersion = 1;

} // namespace

StitchController::StitchController(QObject *parent)
    : QObject(parent)
    , m_outputDirectory(defaultOutputDirectory())
    , m_rightOutputDirectory(defaultRightOutputDirectory())
{
    // A node can print thousands of lines at once, and every update shows the whole log again
    m_logUpdateTimer.setSingleShot(true);
    m_logUpdateTimer.setInterval(250);
    connect(&m_logUpdateTimer, &QTimer::timeout, this, &StitchController::logTextChanged);

    StitchSettings::self()->load();
    applyApplicationSettings();
    loadRecentJobs();
    // The names of the output subfolders are always taken from the settings
    connect(StitchSettings::self(), &StitchSettings::configChanged, this, &StitchController::emitCommandSignals);

    m_progressTimer.setInterval(1000);
    connect(&m_progressTimer, &QTimer::timeout, this, [this]() {
        updateProgress();
    });

    // C-Job can be started after C-Stitch, or be restarted
    m_cjobReconnectTimer.setInterval(2000);
    connect(&m_cjobReconnectTimer, &QTimer::timeout, this, &StitchController::connectToCJobServer);
}

StitchController::~StitchController()
{
    // The threads that index a sequence use this object
    const QList<QThread *> threads = findChildren<QThread *>(Qt::FindDirectChildrenOnly);
    for (QThread *thread : threads) {
        thread->requestInterruption();
    }
    for (QThread *thread : threads) {
        thread->wait();
    }
}

QString StitchController::normalizedPath(QString path)
{
    path = path.trimmed();
    if (path.startsWith(QStringLiteral("file://"))) {
        path = QUrl(path).toLocalFile();
    }
    return QDir::toNativeSeparators(path);
}

QString StitchController::cleanNativePath(const QString &path)
{
    if (path.trimmed().isEmpty()) {
        return QString();
    }
    return QDir::toNativeSeparators(QDir::cleanPath(path));
}

QString StitchController::absolutePathFromWorkingDirectory(const QString &path)
{
    if (path.trimmed().isEmpty()) {
        return QString();
    }
    const QString cleanPath = QDir::cleanPath(QDir::fromNativeSeparators(path));
    if (QDir::isAbsolutePath(cleanPath)) {
        return cleanPath;
    }
    return QDir::cleanPath(QDir(QCoreApplication::applicationDirPath()).filePath(cleanPath));
}

bool StitchController::setFace(QString &target, const QString &path)
{
    const QString value = normalizedPath(path);
    const bool changed = setFaceValue(target, value);
    bool completedFaces = false;
    if (m_autoDetectCubemapFaces && !m_applyingApplicationSettings && !value.isEmpty()) {
        completedFaces = completeCubemapFacesFromPath(value);
    }

    // Auto-extract filename stem from the loaded face path and set as outputName.
    // This extracts the meaningful name portion by removing separators followed by
    // eye/face designations, index numbers, etc. Updates every time a new file is
    // loaded (not when applying saved settings).
    if (!m_applyingApplicationSettings && !value.isEmpty()) {
        QString stem = extractFilenameStem(value);
        if (!stem.isEmpty() && m_outputName != stem) {
            m_outputName = stem;
            Q_EMIT outputChanged();
        }
    }

    if (changed || completedFaces) {
        Q_EMIT faceInputsChanged();
        emitCommandSignals();
    }
    if (!m_applyingApplicationSettings && !value.isEmpty() && (changed || completedFaces)) {
        indexSequence(true);
    }
    return changed || completedFaces;
}

bool StitchController::setFaceValue(QString &target, const QString &path)
{
    const QString value = normalizedPath(path);
    if (target == value) {
        return false;
    }
    target = value;
    return true;
}

QString StitchController::extractFilenameStem(const QString &filePath)
{
    if (filePath.isEmpty()) {
        return QString();
    }

    // Get just the filename without directory path
    QFileInfo fi(filePath);
    QString fileName = fi.completeBaseName();  // Filename without extension

    // Remove trailing index numbers: everything after the last sequence of 
    // letters/digits followed by only digits at the end
    // e.g., "myimage_0001" -> "myimage", "photo.2024.07.15_0042" -> "photo.2024.07.15"
    
    // First, try to strip trailing numbers that look like frame indices
    // Pattern: optional separator (_ . -) followed by digits at the end
    QRegularExpression indexRe(QStringLiteral("([_.\\-])\\d+$"));
    QRegularExpressionMatch match = indexRe.match(fileName);
    if (match.hasMatch()) {
        fileName = fileName.left(match.capturedStart());
    }

    // Then strip trailing eye/face designations such as "_L", ".left" or "_LEFT_Top", so
    // "Dome_Show_Intro_LL_0001" becomes "Dome_Show_Intro" rather than just "Dome"
    static const QRegularExpression designationRe(
        QStringLiteral("([_.\\-])(left|right|top|bottom|front|back|mono|stereo|eye|l|r|t|b|ll|lr|lt|lb|rl|rr|rt|rb)$"),
        QRegularExpression::CaseInsensitiveOption);
    for (match = designationRe.match(fileName); match.hasMatch(); match = designationRe.match(fileName)) {
        fileName = fileName.left(match.capturedStart());
    }

    // Clean up: remove trailing special characters
    while (!fileName.isEmpty() && (fileName.back().isSpace() || fileName.back() == QLatin1Char('_') || 
           fileName.back() == QLatin1Char('.') || fileName.back() == QLatin1Char('-'))) {
        fileName.chop(1);
    }

    return fileName;
}

bool StitchController::completeCubemapFacesFromPath(const QString &path)
{
    const QFileInfo selected(path);
    QDir cubemapDirectory = selected.absoluteDir();
    const QString selectedFolder = cubemapDirectory.dirName();
    if (!selected.isFile() || !cubemapDirectory.cdUp()) {
        return false;
    }
    const QStringList folders = cubemapDirectory.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    const QString fileName = selected.fileName();

    // The file in the folder with this name, or an empty string if there is none
    const auto fileInFolder = [&](const QString &name) {
        const auto folder = std::ranges::find_if(folders, [&name](const QString &other) {
            return other.compare(name, Qt::CaseInsensitive) == 0;
        });
        if (folder == folders.end()) {
            return QString();
        }
        const QFileInfo file(cubemapDirectory.filePath(*folder + QLatin1Char('/') + fileName));
        return file.isFile() ? QDir::toNativeSeparators(file.absoluteFilePath()) : QString();
    };

    // The other faces are in the folders with the same name as the selected one except for the code. The
    // name can contain more than one code, so use the one that gives the most faces.
    QStringList faces;
    qsizetype faceCount = 1;  // The selected file itself is always found
    for (const QStringList &codes : CubemapFolderCodes) {
        for (const QString &code : codes) {
            for (const QRegularExpressionMatch &match : folderCodeExpression(code).globalMatch(selectedFolder)) {
                QStringList found;
                for (const QString &faceCode : codes) {
                    QString folder = selectedFolder;
                    found << fileInFolder(folder.replace(match.capturedStart(), match.capturedLength(), faceCode));
                }
                const qsizetype count = found.size() - found.count(QString());
                if (count > faceCount) {
                    faces = found;
                    faceCount = count;
                }
            }
        }
    }

    // The names can also differ in other ways, such as "1_LL" and "2_LR". Then every code must be there
    // only once, since the folders could otherwise be from different cubemaps.
    if (faces.isEmpty()) {
        for (const QStringList &codes : CubemapFolderCodes) {
            QStringList matches;
            bool ambiguous = false;
            for (const QString &code : codes) {
                const QStringList withCode = folders.filter(folderCodeExpression(code));
                ambiguous = ambiguous || withCode.size() > 1;
                matches << withCode.value(0);
            }
            if (!ambiguous && matches.contains(selectedFolder, Qt::CaseInsensitive)) {
                for (const QString &folder : std::as_const(matches)) {
                    faces << fileInFolder(folder);
                }
                break;
            }
        }
    }
    if (faces.size() - faces.count(QString()) < 2) {
        return false;
    }

    QString *const targets[] = {
        &m_leftFace, &m_rightFace, &m_topFace, &m_bottomFace,
        &m_rightLeftFace, &m_rightRightFace, &m_rightTopFace, &m_rightBottomFace
    };
    bool changed = false;
    for (qsizetype index = 0; index < faces.size(); ++index) {
        if (!faces.at(index).isEmpty()) {
            changed = setFaceValue(*targets[index], faces.at(index)) || changed;
        }
    }

    // Stereo follows whether there is a complete right-eye cubemap
    const bool hasRightEyeFaces = !faces.mid(4).contains(QString());
    if (hasRightEyeFaces != m_stereo) {
        m_stereo = hasRightEyeFaces;
        changed = true;
        Q_EMIT stitchSettingsChanged();
    }
    return changed;
}

QString StitchController::leftFace() const { return m_leftFace; }
void StitchController::setLeftFace(const QString &path) { setFace(m_leftFace, path); }
QString StitchController::rightFace() const { return m_rightFace; }
void StitchController::setRightFace(const QString &path) { setFace(m_rightFace, path); }
QString StitchController::topFace() const { return m_topFace; }
void StitchController::setTopFace(const QString &path) { setFace(m_topFace, path); }
QString StitchController::bottomFace() const { return m_bottomFace; }
void StitchController::setBottomFace(const QString &path) { setFace(m_bottomFace, path); }
QString StitchController::rightLeftFace() const { return m_rightLeftFace; }
void StitchController::setRightLeftFace(const QString &path) { setFace(m_rightLeftFace, path); }
QString StitchController::rightRightFace() const { return m_rightRightFace; }
void StitchController::setRightRightFace(const QString &path) { setFace(m_rightRightFace, path); }
QString StitchController::rightTopFace() const { return m_rightTopFace; }
void StitchController::setRightTopFace(const QString &path) { setFace(m_rightTopFace, path); }
QString StitchController::rightBottomFace() const { return m_rightBottomFace; }
void StitchController::setRightBottomFace(const QString &path) { setFace(m_rightBottomFace, path); }

QString StitchController::outputDirectory() const { return m_outputDirectory; }
void StitchController::setOutputDirectory(const QString &path)
{
    const QString value = normalizedPath(path);
    if (m_outputDirectory == value) return;
    m_outputDirectory = value;
    Q_EMIT outputChanged();
    emitCommandSignals();
}

QString StitchController::rightOutputDirectory() const { return m_rightOutputDirectory; }
void StitchController::setRightOutputDirectory(const QString &path)
{
    const QString value = normalizedPath(path);
    if (m_rightOutputDirectory == value) return;
    m_rightOutputDirectory = value;
    Q_EMIT outputChanged();
    emitCommandSignals();
}

QString StitchController::outputName() const { return m_outputName; }
void StitchController::setOutputName(const QString &name)
{
    const QString value = name.trimmed();
    if (m_outputName == value) return;
    m_outputName = value;
    Q_EMIT outputChanged();
    emitCommandSignals();
}

bool StitchController::stereo() const { return m_stereo; }
void StitchController::setStereo(bool stereo)
{
    if (m_stereo == stereo) return;
    m_stereo = stereo;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

QString StitchController::stereoEye() const { return m_stereoEye; }
void StitchController::setStereoEye(const QString &eye)
{
    const QString value = normalizedStereoEye(eye);
    if (m_stereoEye == value) return;
    m_stereoEye = value;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

bool StitchController::alpha() const { return m_alpha; }
void StitchController::setAlpha(bool alpha)
{
    if (m_alpha == alpha) return;
    m_alpha = alpha;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

bool StitchController::fxaa() const { return m_fxaa; }
void StitchController::setFxaa(bool fxaa)
{
    if (m_fxaa == fxaa) return;
    m_fxaa = fxaa;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

bool StitchController::cubic() const { return m_cubic; }
void StitchController::setCubic(bool cubic)
{
    if (m_cubic == cubic) return;
    m_cubic = cubic;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

bool StitchController::autoDetectCubemapFaces() const { return m_autoDetectCubemapFaces; }
void StitchController::setAutoDetectCubemapFaces(bool autoDetect)
{
    if (m_autoDetectCubemapFaces == autoDetect) return;
    m_autoDetectCubemapFaces = autoDetect;
    Q_EMIT stitchSettingsChanged();
}

double StitchController::fisheyeFov() const { return m_fisheyeFov; }
void StitchController::setFisheyeFov(double fov)
{
    // Four cubemap faces cover a hemisphere at most; the node clamps to the same limit
    const double value = std::clamp(fov, 1.0, 180.0);
    if (qFuzzyCompare(m_fisheyeFov, value)) return;
    m_fisheyeFov = value;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

double StitchController::eyeSeparation() const { return m_eyeSeparation; }
void StitchController::setEyeSeparation(double value)
{
    value = std::clamp(value, 0.0, 2.0);
    if (qFuzzyCompare(m_eyeSeparation, value)) return;
    m_eyeSeparation = value;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

double StitchController::domeDiameter() const { return m_domeDiameter; }
void StitchController::setDomeDiameter(double value)
{
    value = std::max(0.001, value);
    if (qFuzzyCompare(m_domeDiameter, value)) return;
    m_domeDiameter = value;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

int StitchController::resolution() const { return m_resolution; }
void StitchController::setResolution(int resolution)
{
    const int value = std::clamp(resolution, 64, 32768);
    if (m_resolution == value) return;
    m_resolution = value;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

int StitchController::cubemapResolution() const { return m_cubemapResolution; }
void StitchController::setCubemapResolution(int resolution)
{
    const int value = std::clamp(resolution, 64, 32768);
    if (m_cubemapResolution == value) return;
    m_cubemapResolution = value;
    Q_EMIT stitchSettingsChanged();
    emitCommandSignals();
}

QString StitchController::format() const { return m_format; }
void StitchController::setFormat(const QString &format)
{
    const QString value = normalizedFormat(format);
    if (m_format == value) return;
    m_format = value;
    Q_EMIT encodingChanged();
    emitCommandSignals();
}

int StitchController::compression() const { return m_compression; }
void StitchController::setCompression(int compression)
{
    const int value = std::clamp(compression, 0, 9);
    if (m_compression == value) return;
    m_compression = value;
    Q_EMIT encodingChanged();
    emitCommandSignals();
}

int StitchController::quality() const { return m_quality; }
void StitchController::setQuality(int quality)
{
    const int value = std::clamp(quality, 1, 100);
    if (m_quality == value) return;
    m_quality = value;
    Q_EMIT encodingChanged();
    emitCommandSignals();
}

int StitchController::loadingThreads() const { return m_loadingThreads; }
void StitchController::setLoadingThreads(int loadingThreads)
{
    const int value = normalizedCubemapThreadCount(loadingThreads);
    if (m_loadingThreads == value) return;
    m_loadingThreads = value;
    Q_EMIT encodingChanged();
    emitCommandSignals();
}

int StitchController::encodingThreads() const { return m_encodingThreads; }
void StitchController::setEncodingThreads(int encodingThreads)
{
    const int value = std::clamp(encodingThreads, 1, 128);
    if (m_encodingThreads == value) return;
    m_encodingThreads = value;
    Q_EMIT encodingChanged();
    emitCommandSignals();
}

int StitchController::startIndex() const { return m_startIndex; }
void StitchController::setStartIndex(int index)
{
    if (m_startIndex == index) return;
    m_startIndex = index;
    m_numberingFrameList.clear();
    Q_EMIT sequenceChanged();
    emitCommandSignals();
}

int StitchController::stopIndex() const { return m_stopIndex; }
void StitchController::setStopIndex(int index)
{
    if (m_stopIndex == index) return;
    m_stopIndex = index;
    m_numberingFrameList.clear();
    Q_EMIT sequenceChanged();
    emitCommandSignals();
}

int StitchController::outputStartIndex() const { return m_outputStartIndex; }
void StitchController::setOutputStartIndex(int index)
{
    if (m_outputStartIndex == index) return;
    m_outputStartIndex = index;
    Q_EMIT sequenceChanged();
    emitCommandSignals();
}

int StitchController::steps() const { return m_steps; }
void StitchController::setSteps(int steps)
{
    const int value = std::max(1, steps);
    if (m_steps == value) return;
    m_steps = value;
    m_numberingFrameList.clear();
    Q_EMIT sequenceChanged();
    emitCommandSignals();
}

QString StitchController::customFrameList() const { return m_customFrameList; }
void StitchController::setCustomFrameList(const QString &list)
{
    const QString value = list.trimmed();
    if (m_customFrameList == value) return;
    m_customFrameList = value;
    m_numberingFrameList.clear();
    Q_EMIT sequenceChanged();
    emitCommandSignals();
}

int StitchController::loadTextureAttemptsMax() const { return m_loadTextureAttemptsMax; }
void StitchController::setLoadTextureAttemptsMax(int attempts)
{
    const int value = std::clamp(attempts, 1, 1000);
    if (m_loadTextureAttemptsMax == value) return;
    m_loadTextureAttemptsMax = value;
    Q_EMIT sequenceChanged();
    emitCommandSignals();
}

int StitchController::loadTextureAttemptsSleep() const { return m_loadTextureAttemptsSleep; }
void StitchController::setLoadTextureAttemptsSleep(int seconds)
{
    const int value = std::clamp(seconds, 0, 3600);
    if (m_loadTextureAttemptsSleep == value) return;
    m_loadTextureAttemptsSleep = value;
    Q_EMIT sequenceChanged();
    emitCommandSignals();
}

int StitchController::leftRotation() const { return m_leftRotation; }
void StitchController::setLeftRotation(int rotation)
{
    const int value = clampedRotation(rotation);
    if (m_leftRotation == value) return;
    m_leftRotation = value;
    Q_EMIT rotationsChanged();
    emitCommandSignals();
}

int StitchController::rightRotation() const { return m_rightRotation; }
void StitchController::setRightRotation(int rotation)
{
    const int value = clampedRotation(rotation);
    if (m_rightRotation == value) return;
    m_rightRotation = value;
    Q_EMIT rotationsChanged();
    emitCommandSignals();
}

int StitchController::topRotation() const { return m_topRotation; }
void StitchController::setTopRotation(int rotation)
{
    const int value = clampedRotation(rotation);
    if (m_topRotation == value) return;
    m_topRotation = value;
    Q_EMIT rotationsChanged();
    emitCommandSignals();
}

int StitchController::bottomRotation() const { return m_bottomRotation; }
void StitchController::setBottomRotation(int rotation)
{
    const int value = clampedRotation(rotation);
    if (m_bottomRotation == value) return;
    m_bottomRotation = value;
    Q_EMIT rotationsChanged();
    emitCommandSignals();
}

bool StitchController::running() const { return !m_activeProcesses.isEmpty(); }
bool StitchController::lastRunFailed() const { return m_lastRunFailed; }
bool StitchController::sequenceIndexing() const { return m_sequenceIndexing; }
QString StitchController::sequenceStatus() const { return m_sequenceStatus; }
int StitchController::progressCompleted() const { return m_progressCompleted; }
int StitchController::progressTotal() const { return m_progressTotal; }
double StitchController::progress() const
{
    if (m_progressTotal <= 0) {
        return 0.0;
    }
    return std::clamp(static_cast<double>(m_progressCompleted) / static_cast<double>(m_progressTotal), 0.0, 1.0);
}
QString StitchController::progressStatus() const
{
    if (m_progressTotal <= 0) {
        return running() ? QStringLiteral("Preparing stitch jobs...") : QStringLiteral("No stitch running.");
    }
    if (running()) {
        return QStringLiteral("%1 of %2 frame(s)").arg(m_progressCompleted).arg(m_progressTotal);
    }
    return QStringLiteral("%1 of %2 frame(s) complete").arg(m_progressCompleted).arg(m_progressTotal);
}
QString StitchController::elapsedTime() const { return formattedElapsedTime(); }
QString StitchController::remainingTime() const { return formattedRemainingTime(); }
QString StitchController::logText() const { return m_logText; }

QStringList StitchController::buildArguments(const JobInfo &job, StitchEye eye, bool verifyOnly)
{
    QStringList arguments;
    
    // New path structure: OutputDirectory/OutputName/SubDir/
    // The subdirectory is the lowest folder, containing files named OutputName[_L|_R]
    // Example paths:
    // Mono:  C:/output/myproject/mono/      -> contains stitched.png
    // Left:  C:/output/myproject/left/      -> contains stitched_L.png
    // Right: C:/output/myproject/right/     -> contains stitched_R.png
    
    const QString outputName = job.outputName.trimmed().isEmpty() ? QStringLiteral("stitched") : job.outputName;
    const QDir outputRoot(absolutePathFromWorkingDirectory(job.outputDirectory));
    
    // Get the appropriate subdirectory for this eye type
    const QString subDir = [eye]() -> QString {
        switch (eye) {
            case StitchEye::Mono: return StitchSettings::self()->monoSubDir();
            case StitchEye::Left: return StitchSettings::self()->leftSubDir();
            case StitchEye::Right: return StitchSettings::self()->rightSubDir();
        }
        return StitchSettings::self()->monoSubDir();
    }();
    
    // Construct path: OutputDirectory/OutputName/SubDir/Filename
    // The stitcher needs the full path including filename to increment it
    QString outputFolder;
    switch (eye) {
        case StitchEye::Mono:
            outputFolder = outputRoot.filePath(outputName + QLatin1Char('/') + subDir + QLatin1Char('/') + outputName);
            break;
        case StitchEye::Left:
            outputFolder = outputRoot.filePath(outputName + QLatin1Char('/') + subDir + QLatin1Char('/') + outputName + QStringLiteral("_L"));
            break;
        case StitchEye::Right:
            outputFolder = outputRoot.filePath(outputName + QLatin1Char('/') + subDir + QLatin1Char('/') + outputName + QStringLiteral("_R"));
            break;
    }
    
    const bool leftEye = eye == StitchEye::Mono || eye == StitchEye::Left;
    
    arguments << QStringLiteral("--node")
              << QStringLiteral("-leftPath") << cleanNativePath(outputFolder)
              << QStringLiteral("-eye") << (eye == StitchEye::Left ? QStringLiteral("left") : (eye == StitchEye::Right ? QStringLiteral("right") : QStringLiteral("mono")))
              << QStringLiteral("-tex") << cleanNativePath(absolutePathFromWorkingDirectory(leftEye ? job.leftFace : job.rightLeftFace))
              << QStringLiteral("-tex") << cleanNativePath(absolutePathFromWorkingDirectory(leftEye ? job.rightFace : job.rightRightFace))
              << QStringLiteral("-tex") << cleanNativePath(absolutePathFromWorkingDirectory(leftEye ? job.topFace : job.rightTopFace))
              << QStringLiteral("-tex") << cleanNativePath(absolutePathFromWorkingDirectory(leftEye ? job.bottomFace : job.rightBottomFace));

    arguments << QStringLiteral("-start") << QString::number(job.outputStartIndex)
              << QStringLiteral("-steps") << QString::number(job.steps)
              << QStringLiteral("-seq") << QString::number(job.startIndex) << QString::number(job.stopIndex)
              << QStringLiteral("-loadTextureAttemptsMax") << QString::number(job.loadTextureAttemptsMax)
              << QStringLiteral("-loadTextureAttemptsSleep") << QString::number(job.loadTextureAttemptsSleep)
              << QStringLiteral("-rot") << QString::number(job.leftRotation) << QString::number(job.rightRotation) << QString::number(job.topRotation) << QString::number(job.bottomRotation)
              << QStringLiteral("-alpha") << QString::number(job.alpha ? 1 : 0)
              << QStringLiteral("-stereo") << QStringLiteral("0")
              << QStringLiteral("-fxaa") << QString::number(job.fxaa ? 1 : 0)
              << QStringLiteral("-cubic") << QString::number(job.cubic ? 1 : 0)
              << QStringLiteral("-fisheyeFov") << QString::number(job.fisheyeFov, 'f', 4)
              << QStringLiteral("-eyeSep") << QString::number(job.eyeSeparation, 'f', 6)
              << QStringLiteral("-diameter") << QString::number(job.domeDiameter, 'f', 6)
              << QStringLiteral("-res") << QString::number(job.resolution)
              << QStringLiteral("-cubemap") << QString::number(job.cubemapResolution)
              << QStringLiteral("-format") << job.format
              << QStringLiteral("-compression") << QString::number(job.compression)
              << QStringLiteral("-quality") << QString::number(job.quality)
              << QStringLiteral("-loadingThreads") << QString::number(job.loadingThreads)
              << QStringLiteral("-encodingThreads") << QString::number(job.encodingThreads);

    if (!job.customFrameList.trimmed().isEmpty()) {
        arguments << QStringLiteral("-indices") << job.customFrameList.trimmed();
        if (!job.numberingFrameList.isEmpty()) {
            arguments << QStringLiteral("-numberingIndices") << job.numberingFrameList;
        }
    }

    if (verifyOnly) {
        arguments << QStringLiteral("-verifyOnly");
    }
    return arguments;
}

namespace {
int frameCountFor(const QString &customFrameList, int startIndex, int stopIndex, int steps)
{
    const QVector<int> customFrames = parseCustomFrameList(customFrameList);
    if (!customFrames.isEmpty()) {
        return customFrames.size();
    }
    const int first = std::min(startIndex, stopIndex);
    const int last = std::max(startIndex, stopIndex);
    return ((last - first) / std::max(1, steps)) + 1;
}
} // namespace

int StitchController::expectedFrameCount(const JobInfo &job)
{
    return frameCountFor(job.customFrameList, job.startIndex, job.stopIndex, job.steps);
}

int StitchController::expectedFrameCount() const
{
    return frameCountFor(m_customFrameList, m_startIndex, m_stopIndex, m_steps);
}

QVector<StitchController::ProcessLaunch> StitchController::buildLaunches(const JobInfo &job, bool verifyOnly)
{
    QVector<ProcessLaunch> launches;
    const int totalFrames = expectedFrameCount(job);
    if (!job.stereo) {
        launches.push_back({ buildArguments(job, StitchEye::Mono, verifyOnly), verifyOnly ? QStringLiteral("Verifying mono") : QStringLiteral("Launching mono"), totalFrames });
        return launches;
    }

    if (job.stereoEye != QStringLiteral("right")) {
        launches.push_back({ buildArguments(job, StitchEye::Left, verifyOnly), verifyOnly ? QStringLiteral("Verifying left eye") : QStringLiteral("Launching left eye"), totalFrames });
    }
    if (job.stereoEye != QStringLiteral("left")) {
        launches.push_back({ buildArguments(job, StitchEye::Right, verifyOnly), verifyOnly ? QStringLiteral("Verifying right eye") : QStringLiteral("Launching right eye"), totalFrames });
    }
    return launches;
}

QString StitchController::quoteArgument(const QString &argument)
{
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9_.:/+-]+$"));
    if (plain.match(argument).hasMatch()) {
        return argument;
    }
    // Backslashes are only special in front of a quote, where they must be doubled
    static const QRegularExpression backslashesAndQuote(QStringLiteral("(\\\\*)\""));
    static const QRegularExpression backslashesAtEnd(QStringLiteral("(\\\\+)$"));
    QString quoted = argument;
    quoted.replace(backslashesAndQuote, QStringLiteral("\\1\\1\\\""));
    quoted.replace(backslashesAtEnd, QStringLiteral("\\1\\1"));
    return QLatin1Char('"') + quoted + QLatin1Char('"');
}

QString StitchController::commandLinePreview() const
{
    // Show the command line arguments for each stitch job that will be launched
    // The paths shown are passed to --node, which creates them when it starts
    
    QStringList output;
    const QVector<ProcessLaunch> launches = buildLaunches(currentJobInfo(), false);
    
    for (const ProcessLaunch &launch : launches) {
        QStringList arguments;
        for (const QString &argument : launch.arguments) {
            arguments << quoteArgument(argument);
        }
        output << arguments.join(QLatin1Char(' '));
    }
    
    return output.join(QLatin1Char('\n'));
}

QString StitchController::firstSequencePath() const
{
    const QStringList paths = { m_leftFace, m_rightFace, m_topFace, m_bottomFace, m_rightLeftFace, m_rightRightFace, m_rightTopFace, m_rightBottomFace };
    for (const QString &path : paths) {
        if (!path.trimmed().isEmpty()) {
            return path;
        }
    }
    return QString();
}

void StitchController::indexSequence(bool adoptDetectedRange)
{
    const QString path = firstSequencePath();
    const int requestId = ++m_sequenceIndexRequestId;
    if (path.isEmpty()) {
        m_sequenceIndexing = false;
        m_sequenceStatus = QStringLiteral("Choose at least one cubemap face before indexing.");
        Q_EMIT sequenceStatusChanged();
        return;
    }

    m_sequenceIndexing = true;
    m_sequenceStatus = QStringLiteral("Indexing image sequence...");
    Q_EMIT sequenceStatusChanged();

    // The results of earlier requests are not used
    for (QThread *thread : findChildren<QThread *>(Qt::FindDirectChildrenOnly)) {
        thread->requestInterruption();
    }

    QThread *thread = QThread::create([this, path, adoptDetectedRange, requestId]() {
        const ImageSequenceScanResult result = ImageSequenceUtils::scanImageSequence(path, [](int) {
            return !QThread::currentThread()->isInterruptionRequested();
        });
        QMetaObject::invokeMethod(this, [this, result, adoptDetectedRange, requestId]() {
            if (requestId != m_sequenceIndexRequestId) {
                return;
            }
            m_sequenceIndexing = false;
            if (result.ok) {
                if (adoptDetectedRange) {
                    m_startIndex = result.firstIndex;
                    m_stopIndex = result.lastIndex;
                    m_numberingFrameList.clear();
                    Q_EMIT sequenceChanged();
                }

                // Log dimension check results
                QString dimensionLog;
                if (result.dimensions.width > 0 && result.dimensions.height > 0) {
                    if (result.allMatch) {
                        dimensionLog = QStringLiteral("All %1 readable frames have matching dimensions: %2x%3")
                            .arg(result.count - result.unreadableFrames)
                            .arg(result.dimensions.width)
                            .arg(result.dimensions.height);
                        if (result.unreadableFrames > 0) {
                            dimensionLog += QStringLiteral("; %1 frame(s) could not be read").arg(result.unreadableFrames);
                        }
                    } else {
                        dimensionLog = QStringLiteral("Frame dimensions do not match. First frame: %1x%2")
                            .arg(result.dimensions.width)
                            .arg(result.dimensions.height);
                    }

                    // Only a newly chosen sequence adopts detected resolutions. Re-indexing saved
                    // settings at startup must keep the resolutions the user saved
                    if (adoptDetectedRange) {
                        // Cubemap resolution follows the first frame's larger dimension
                        const int detectedResolution = std::max(result.dimensions.width, result.dimensions.height);
                        if (m_cubemapResolution != detectedResolution) {
                            m_cubemapResolution = detectedResolution;
                            Q_EMIT stitchSettingsChanged();
                            dimensionLog += QStringLiteral(" (cubemap resolution set to %1)").arg(detectedResolution);
                        }

                        // Output resolution defaults to 2x the cubemap resolution
                        const int detectedOutputResolution = std::clamp(detectedResolution * 2, 256, 16384);
                        if (m_resolution != detectedOutputResolution) {
                            m_resolution = detectedOutputResolution;
                            Q_EMIT stitchSettingsChanged();
                            dimensionLog += QStringLiteral(", output resolution set to %1x%2").arg(detectedOutputResolution).arg(detectedOutputResolution);
                        }
                    }
                } else {
                    dimensionLog = QStringLiteral("Could not determine image dimensions.");
                }
                appendLog(dimensionLog);

                m_sequenceStatus = QStringLiteral("Indexed %1 frame(s), %2 -> %3%4.")
                    .arg(result.count)
                    .arg(result.firstIndex)
                    .arg(result.lastIndex)
                    .arg(result.missingFrames ? QStringLiteral(" with gaps") : QString());
            }
            else {
                m_sequenceStatus = result.message.isEmpty() ? QStringLiteral("No numbered sequence detected.") : result.message;
            }
            Q_EMIT sequenceStatusChanged();
            emitCommandSignals();
        }, Qt::QueuedConnection);
    });
    thread->setParent(this);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

bool StitchController::validateLaunchInputs(const JobInfo &job)
{
    const bool needsLeftEye = !job.stereo || job.stereoEye != QStringLiteral("right");
    const bool needsRightEye = job.stereo && job.stereoEye != QStringLiteral("left");

    if (needsLeftEye) {
        const QStringList requiredLeft = { job.leftFace, job.rightFace, job.topFace, job.bottomFace };
        if (std::ranges::any_of(requiredLeft, [](const QString &path) { return path.trimmed().isEmpty(); })) {
            appendLog(QStringLiteral("Left/mono cubemap requires left, right, top, and bottom faces."));
            return false;
        }
    }
    if (needsRightEye) {
        const QStringList requiredRight = { job.rightLeftFace, job.rightRightFace, job.rightTopFace, job.rightBottomFace };
        if (std::ranges::any_of(requiredRight, [](const QString &path) { return path.trimmed().isEmpty(); })) {
            appendLog(QStringLiteral("Right-eye cubemap requires left, right, top, and bottom faces."));
            return false;
        }
    }
    if (job.outputName.trimmed().isEmpty()) {
        appendLog(QStringLiteral("Output filename is required."));
        return false;
    }
    if (job.outputDirectory.trimmed().isEmpty()) {
        appendLog(QStringLiteral("Output directory is required."));
        return false;
    }
    return true;
}

bool StitchController::startJob(const JobInfo &job, bool verifyOnly, const QString &queueJobId, const QString &cjobJobId)
{
    if (running()) {
        appendLog(QStringLiteral("C-Stitch node is already running."));
        return false;
    }

    m_abortRequested = false;
    m_runIncomplete = false;
    m_lastRunFailed = false;
    Q_EMIT lastRunFailedChanged();
    m_runFailedFrames.clear();
    m_runningRecentId.clear();
    m_runningQueueJobId = queueJobId;
    m_currentCJobJobId = cjobJobId;
    if (!queueJobId.isEmpty()) {
        const int index = queueIndexOf(queueJobId);
        if (index >= 0) {
            m_queue[index].status = QStringLiteral("Running");
        }
        Q_EMIT internalQueueChanged();
    }
    Q_EMIT runningJobIndexChanged();

    startNodeProcesses(job, buildLaunches(job, verifyOnly));
    if (running()) {
        if (!verifyOnly) {
            recordRecentJob(job);
        }
        return true;
    }

    // Nothing started (invalid inputs or every process failed to start): settle the job now,
    // since no process will finish and trigger it later
    m_processFailure = true;
    finishJob();
    return false;
}

void StitchController::startNodeProcesses(const JobInfo &job, QVector<ProcessLaunch> launches)
{
    if (!validateLaunchInputs(job)) {
        return;
    }

    // Output paths for each eye type:
    // Mono:  OutputDirectory/OutputName/MonoSubDir/
    // Left:  OutputDirectory/OutputName/LeftSubDir/  
    // Right: OutputDirectory/OutputName/RightSubDir/
    // Note: C-Stitch node creates these directories when it starts

    int totalFrames = 0;
    for (const ProcessLaunch &launch : launches) {
        totalFrames += launch.totalFrames;
    }
    resetProgress(totalFrames);
    appendLog(QStringLiteral("Existing output files are overwritten."));

    const QVector<ProcessLaunch> launchCopies = std::move(launches);
    for (const ProcessLaunch &launch : launchCopies) {
        startNodeProcess(launch);
    }
    if (m_activeProcesses.isEmpty()) {
        m_progressTimer.stop();
        return;
    }

    Q_EMIT runningChanged();
    updateProgress();
}

void StitchController::startNodeProcess(const ProcessLaunch &launch)
{
    auto *process = new QProcess(this);
    QStringList arguments = launch.arguments;
    for (QString &argument : arguments) {
        if (argument.size() <= MaxListArgumentLength) {
            continue;
        }
        // Deleted together with the process
        auto *file = new QTemporaryFile(QDir::temp().filePath(QStringLiteral("c-stitch-frames-XXXXXX.txt")), process);
        if (file->open() && file->write(argument.toLatin1()) == argument.size()) {
            argument = QLatin1Char('@') + QDir::toNativeSeparators(file->fileName());
        }
        file->close();
    }

    QStringList parts;
    parts << quoteArgument(QCoreApplication::applicationFilePath());
    for (const QString &argument : arguments) {
        parts << quoteArgument(argument);
    }
    appendLog(QStringLiteral("%1: %2").arg(launch.activity, parts.join(QLatin1Char(' '))));

    auto *state = new ProcessState;
    state->launch = launch;
    state->totalFrames = launch.totalFrames;
    state->process = process;
    m_activeProcesses.push_back(state);

    process->setProgram(QCoreApplication::applicationFilePath());
    process->setArguments(arguments);
    process->setWorkingDirectory(QCoreApplication::applicationDirPath());
    process->setProcessChannelMode(QProcess::SeparateChannels);

    connect(process, &QProcess::readyReadStandardOutput, this, [this, state]() {
        handleProcessOutput(state, QProcess::StandardOutput);
    });
    connect(process, &QProcess::readyReadStandardError, this, [this, state]() {
        handleProcessOutput(state, QProcess::StandardError);
    });
    connect(process, &QProcess::started, this, [this, launch]() {
        appendLog(QStringLiteral("%1 started.").arg(launch.activity));
    });
    connect(process, &QProcess::errorOccurred, this, [this, state](QProcess::ProcessError error) {
        state->failed = true;
        appendLog(QStringLiteral("%1 process error: %2").arg(state->launch.activity, state->process->errorString()));
        if (error == QProcess::FailedToStart) {
            QMetaObject::invokeMethod(this, [this, state]() {
                if (m_activeProcesses.contains(state)) {
                    finishNodeProcess(state, -1, QProcess::CrashExit);
                }
            }, Qt::QueuedConnection);
            return;
        }
        updateProgress();
    });
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
        [this, state](int exitCode, QProcess::ExitStatus exitStatus) {
            finishNodeProcess(state, exitCode, exitStatus);
        });

    process->start();
}

void StitchController::finishNodeProcess(ProcessState *state, int exitCode, QProcess::ExitStatus exitStatus)
{
    if (!state || !state->process) {
        return;
    }
    if (state->finishing) {
        return;
    }
    state->finishing = true;

    handleProcessOutput(state, QProcess::StandardOutput);
    handleProcessOutput(state, QProcess::StandardError);
    if (!state->standardOutputBuffer.isEmpty()) {
        processOutputLine(state, QString::fromLocal8Bit(state->standardOutputBuffer), QProcess::StandardOutput);
        state->standardOutputBuffer.clear();
    }
    if (!state->standardErrorBuffer.isEmpty()) {
        processOutputLine(state, QString::fromLocal8Bit(state->standardErrorBuffer), QProcess::StandardError);
        state->standardErrorBuffer.clear();
    }

    // Exit code 2 means the node finished but skipped frames it could not load or save. The other
    // frames are on disk, so count them, but the run as a whole is not a success.
    const bool normalExit = !state->failed && exitStatus == QProcess::NormalExit;
    const bool ok = normalExit && exitCode == 0;
    const bool triedAllFrames = ok || (normalExit && exitCode == ExitCodeFramesSkipped);
    m_processFailure = m_processFailure || !ok;
    m_runIncomplete = m_runIncomplete || !triedAllFrames;
    m_finishedFrames += triedAllFrames ? state->totalFrames : state->completedFrames;
    m_runFailedFrames += state->failedFrames;
    appendLog(QStringLiteral("%1 finished with exit code %2 (%3).").arg(state->launch.activity).arg(exitCode).arg(exitStatus == QProcess::NormalExit ? QStringLiteral("normal") : QStringLiteral("crashed")));

    QProcess *process = state->process;
    m_activeProcesses.removeOne(state);
    process->deleteLater();
    delete state;

    if (m_activeProcesses.isEmpty()) {
        m_progressTimer.stop();
        m_progressCompleted = m_processFailure ? std::min(m_progressCompleted, m_progressTotal) : m_progressTotal;
        Q_EMIT runningChanged();
        finishJob();
        if (!m_waitingCJobJobId.isEmpty()) {
            QMetaObject::invokeMethod(this, [this]() {
                if (!running() && !m_waitingCJobJobId.isEmpty()) {
                    launchCJobJob(std::exchange(m_waitingCJobJobId, QString()));
                }
            }, Qt::QueuedConnection);
        }
    }
    updateProgress();
}

void StitchController::finishJob()
{
    // Settles a finished run: reports it to C-Job and updates the queue entry it came from.
    // A run that did not start from the queue (Stitch/Verify buttons) leaves the queue alone.
    const bool aborted = m_abortRequested;
    const bool succeeded = !m_processFailure && !aborted;
    QVector<int> failedFrames = m_runFailedFrames;
    std::ranges::sort(failedFrames);
    failedFrames.erase(std::ranges::unique(failedFrames).begin(), failedFrames.end());  // A frame can fail for both eyes
    // Without the frames that a crashed node never got to, only the failed ones are left to do
    const bool onlyFramesFailed = !failedFrames.isEmpty() && !m_runIncomplete;
    m_abortRequested = false;
    m_runFailedFrames.clear();
    m_lastRunFailed = !succeeded && !aborted;
    Q_EMIT lastRunFailedChanged();

    if (!failedFrames.isEmpty()) {
        appendLog(QStringLiteral("%1 frame(s) could not be loaded or saved: %2")
            .arg(failedFrames.size()).arg(joinFrameList(failedFrames)));
    }

    finishRecentJob(succeeded ? QStringLiteral("Completed")
        : aborted ? QStringLiteral("Aborted")
        : onlyFramesFailed ? QStringLiteral("Failed frames")
        : QStringLiteral("Failed"));

    if (!m_currentCJobJobId.isEmpty()) {
        const QString status = succeeded ? QStringLiteral("completed")
            : (aborted ? QStringLiteral("aborted") : QStringLiteral("failed"));
        qCInfo(cjobClient) << "Job" << m_currentCJobJobId << "finished with status" << status;
        sendCompleteJob(m_currentCJobJobId, status);
        m_currentCJobJobId.clear();
    }

    if (m_runningQueueJobId.isEmpty()) {
        return;
    }

    const QString jobId = m_runningQueueJobId;
    m_runningQueueJobId.clear();
    const int index = queueIndexOf(jobId);
    if (index >= 0) {
        if (succeeded) {
            m_queue.remove(index);
            m_storedJobs.remove(jobId);
        }
        else if (aborted) {
            m_queue[index].status = QStringLiteral("Aborted");
        }
        else if (onlyFramesFailed) {
            // Keep the job, narrowed to the frames that failed, so running it again only
            // re-renders those (they keep their original output numbers)
            JobInfo &job = m_queue[index];
            if (job.numberingFrameList.isEmpty()) {
                job.numberingFrameList = job.customFrameList;
            }
            job.customFrameList = joinFrameList(failedFrames);
            job.progressTotal = failedFrames.size();
            job.status = QStringLiteral("Failed frames");
            m_storedJobs[jobId] = job;
            appendLog(QStringLiteral("Queue job '%1' kept with its failed frames; run it again to retry them.").arg(job.jobName));
        }
        else {
            m_queue[index].status = QStringLiteral("Failed");
        }
    }
    Q_EMIT runningJobIndexChanged();
    Q_EMIT internalQueueChanged();
    Q_EMIT queueChanged();

    if (!m_internalQueueRunning || m_cjobEnabled) {
        return;
    }
    if (aborted) {
        // An abort is a request to stop, not to move on to the next job
        m_internalQueueRunning = false;
        appendLog(QStringLiteral("Internal queue paused after abort."));
        Q_EMIT internalQueueRunningChanged();
        return;
    }
    if (nextPendingQueueIndex() >= 0) {
        qCInfo(cjobClient) << "Internal queue running - starting next job";
        QMetaObject::invokeMethod(this, [this]() {
            launchNextFromQueue();
        }, Qt::QueuedConnection);
    }
    else {
        m_internalQueueRunning = false;
        appendLog(QStringLiteral("Internal queue finished."));
        Q_EMIT internalQueueRunningChanged();
    }
}

int StitchController::queueIndexOf(const QString &jobId) const
{
    if (jobId.isEmpty()) {
        return -1;
    }
    for (int index = 0; index < m_queue.size(); ++index) {
        if (m_queue.at(index).jobId == jobId) {
            return index;
        }
    }
    return -1;
}

int StitchController::nextPendingQueueIndex() const
{
    for (int index = 0; index < m_queue.size(); ++index) {
        if (m_queue.at(index).status == QStringLiteral("Pending")) {
            return index;
        }
    }
    return -1;
}

int StitchController::runningJobIndex() const
{
    return running() ? queueIndexOf(m_runningQueueJobId) : -1;
}

void StitchController::handleProcessOutput(ProcessState *state, QProcess::ProcessChannel channel)
{
    if (!state || !state->process) {
        return;
    }

    QByteArray &buffer = channel == QProcess::StandardOutput ? state->standardOutputBuffer : state->standardErrorBuffer;
    buffer += channel == QProcess::StandardOutput ? state->process->readAllStandardOutput() : state->process->readAllStandardError();

    qsizetype newline = buffer.indexOf('\n');
    while (newline >= 0) {
        const QByteArray line = buffer.left(newline);
        buffer.remove(0, newline + 1);
        processOutputLine(state, QString::fromLocal8Bit(line), channel);
        newline = buffer.indexOf('\n');
    }
}

void StitchController::processOutputLine(ProcessState *state, const QString &line, QProcess::ProcessChannel channel)
{
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty()) {
        return;
    }

    const QStringList parts = trimmed.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (trimmed.startsWith(QStringLiteral("CriticalError "))) {
        const QString message = trimmed.mid(QStringLiteral("CriticalError ").size()).trimmed();
        appendLog(message);
        state->failed = true;
        return;
    }
    if (channel == QProcess::StandardOutput && parts.size() >= 2 && parts.at(0) == QStringLiteral("FailedFrame")) {
        bool frameOk = false;
        const int frame = parts.at(1).toInt(&frameOk);
        if (frameOk && !state->failedFrames.contains(frame)) {
            state->failedFrames.push_back(frame);
        }
        appendLog(QStringLiteral("[%1] Frame %2 failed: %3").arg(state->launch.activity, parts.at(1),
            trimmed.section(QLatin1Char(' '), 2).trimmed()));
        return;
    }
    if (trimmed.startsWith(QStringLiteral("VerificationWarning "))) {
        const QString message = trimmed.mid(QStringLiteral("VerificationWarning ").size()).trimmed();
        appendLog(QStringLiteral("Warning: %1").arg(message));
        return;
    }
    if (channel == QProcess::StandardOutput && parts.size() >= 4 && parts.at(0) == QStringLiteral("Progress")) {
        bool completedOk = false;
        bool totalOk = false;
        const int completed = parts.at(1).toInt(&completedOk);
        const int total = parts.at(2).toInt(&totalOk);
        if (completedOk && totalOk) {
            state->completedFrames = std::clamp(completed, 0, total);
            state->totalFrames = std::max(state->totalFrames, total);
            updateProgress();
            return;
        }
    }

    appendLog(QStringLiteral("[%1] %2").arg(state->launch.activity, trimmed));
}

void StitchController::resetProgress(int totalFrames)
{
    m_finishedFrames = 0;
    m_progressCompleted = 0;
    m_progressTotal = totalFrames;
    m_processFailure = false;
    m_elapsedTimer.restart();
    m_progressTimer.start();
    Q_EMIT progressChanged();
}

void StitchController::updateProgress()
{
    if (m_abortRequested) {
        return;  // Already reset by abortStitch()
    }
    int activeFrames = 0;
    int activeTotalFrames = 0;
    for (const ProcessState *state : m_activeProcesses) {
        activeFrames += state->completedFrames;
        activeTotalFrames += state->totalFrames;
    }
    if (activeTotalFrames > 0) {
        m_progressTotal = std::max(m_progressTotal, m_finishedFrames + activeTotalFrames);
    }
    m_progressCompleted = std::clamp(m_finishedFrames + activeFrames, 0, std::max(0, m_progressTotal));
    Q_EMIT progressChanged();
}

QString StitchController::formattedElapsedTime() const
{
    if (!m_elapsedTimer.isValid()) {
        return QStringLiteral("00:00:00");
    }
    return formatDuration(m_elapsedTimer.elapsed());
}

QString StitchController::formattedRemainingTime() const
{
    if (!running()) {
        return QStringLiteral("00:00:00");
    }
    if (m_progressCompleted <= 0 || m_progressTotal <= 0) {
        return QStringLiteral("Calculating...");
    }
    const qint64 elapsed = m_elapsedTimer.elapsed();
    const double millisecondsPerFrame = static_cast<double>(elapsed) / static_cast<double>(m_progressCompleted);
    const int remainingFrames = std::max(0, m_progressTotal - m_progressCompleted);
    return formatDuration(static_cast<qint64>(millisecondsPerFrame * remainingFrames));
}

void StitchController::verifyInputs()
{
    startJob(currentJobInfo(), true);
}

void StitchController::launchStitch()
{
    startJob(currentJobInfo(), false);
}

void StitchController::abortStitch()
{
    if (!running()) {
        return;
    }
    
    // Stop progress timer immediately to prevent further updates
    m_progressTimer.stop();
    
    appendLog(QStringLiteral("Aborting active C-Stitch node process(es)."));
    m_abortRequested = true;
    for (ProcessState *state : m_activeProcesses) {
        if (state && state->process && state->process->state() != QProcess::NotRunning) {
            // Use kill() instead of terminate() to force immediate termination
            // terminate() sends SIGTERM which allows graceful shutdown
            // kill() sends SIGKILL which forces immediate process death
            state->process->kill();
        }
    }
    
    // Reset progress state immediately so UI updates right away
    m_finishedFrames = 0;
    m_progressCompleted = 0;
    m_progressTotal = 0;
    m_processFailure = true;
    m_elapsedTimer.invalidate();
    Q_EMIT progressChanged();
    Q_EMIT runningChanged();
}

void StitchController::clearLog()
{
    m_logLines.clear();
    m_logText.clear();
    m_logUpdateTimer.stop();
    Q_EMIT logTextChanged();
}

void StitchController::applyApplicationSettings()
{
    m_applyingApplicationSettings = true;
    setLeftFace(StitchSettings::leftFace());
    setRightFace(StitchSettings::rightFace());
    setTopFace(StitchSettings::topFace());
    setBottomFace(StitchSettings::bottomFace());
    setRightLeftFace(StitchSettings::rightLeftFace());
    setRightRightFace(StitchSettings::rightRightFace());
    setRightTopFace(StitchSettings::rightTopFace());
    setRightBottomFace(StitchSettings::rightBottomFace());
    const QString outputDirectory = normalizedPath(StitchSettings::outputDirectory());
    setOutputDirectory(outputDirectory.isEmpty() ? defaultOutputDirectory() : outputDirectory);
    // Right output directory is no longer used - paths are now constructed as OutputDirectory/OutputName/SubDir/Filename
    setOutputName(StitchSettings::outputName().isEmpty() ? QStringLiteral("stitched") : StitchSettings::outputName());
    setStereo(StitchSettings::stereo());
    setStereoEye(StitchSettings::stereoEye());
    setAlpha(StitchSettings::alpha());
    setFxaa(StitchSettings::fxaa());
    setCubic(StitchSettings::cubic());
    setAutoDetectCubemapFaces(StitchSettings::autoDetectCubemapFaces());
    setFisheyeFov(StitchSettings::fisheyeFov());
    setEyeSeparation(StitchSettings::eyeSeparation());
    setDomeDiameter(StitchSettings::domeDiameter());
    setResolution(StitchSettings::resolution());
    setCubemapResolution(StitchSettings::cubemapResolution());
    setFormat(StitchSettings::format());
    setCompression(StitchSettings::compression());
    setQuality(StitchSettings::quality());
    setLoadingThreads(StitchSettings::loadingThreads());
    setEncodingThreads(StitchSettings::encodingThreads());
    setStartIndex(StitchSettings::startIndex());
    setStopIndex(StitchSettings::stopIndex());
    setOutputStartIndex(StitchSettings::outputStartIndex());
    setSteps(StitchSettings::steps());
    setCustomFrameList(StitchSettings::customFrameList());
    m_numberingFrameList.clear();
    setLoadTextureAttemptsMax(StitchSettings::loadTextureAttemptsMax());
    setLoadTextureAttemptsSleep(StitchSettings::loadTextureAttemptsSleep());
    setLeftRotation(StitchSettings::leftRotation());
    setRightRotation(StitchSettings::rightRotation());
    setTopRotation(StitchSettings::topRotation());
    setBottomRotation(StitchSettings::bottomRotation());
    m_applyingApplicationSettings = false;
    if (!firstSequencePath().isEmpty()) {
        indexSequence(false);
    }
}

void StitchController::appendLog(const QString &message)
{
    const QString trimmed = message.trimmed();
    if (trimmed.isEmpty()) {
        return;
    }
    m_logLines.append(trimmed);
    if (m_logLines.size() > MaxLogLines) {
        // Drop the oldest tenth at once so the text is rebuilt rarely, not on every line
        m_logLines.remove(0, m_logLines.size() - MaxLogLines + MaxLogLines / 10);
        m_logText = m_logLines.join(QLatin1Char('\n'));
    }
    else {
        if (!m_logText.isEmpty()) {
            m_logText += QLatin1Char('\n');
        }
        m_logText += trimmed;
    }
    if (!m_logUpdateTimer.isActive()) {
        m_logUpdateTimer.start();
    }
}

void StitchController::emitCommandSignals()
{
    Q_EMIT commandLinePreviewChanged();
}

// ============= C-Job Implementation =============

void StitchController::connectToCJobServer()
{
    if (m_cjobSocket && m_cjobSocket->state() != QLocalSocket::UnconnectedState) {
        return;
    }
    if (m_cjobSocket) {
        m_cjobSocket->abort();
        m_cjobSocket->deleteLater();
    }
    m_cjobBuffer.clear();

    m_cjobSocket = new QLocalSocket(this);
    connect(m_cjobSocket, &QLocalSocket::connected, this, [this]() {
        appendLog(QStringLiteral("Connected to C-Job."));
        sendRegisterInstance();
        // All jobs, since C-Job may have been restarted. It ignores the ones it already has
        for (const JobInfo &job : std::as_const(m_queue)) {
            if (job.jobId != m_runningQueueJobId) {
                submitToCJob(job.jobId);
            }
        }
        Q_EMIT cjobConnectedChanged();
    });
    connect(m_cjobSocket, &QLocalSocket::disconnected, this, [this]() {
        m_currentCJobJobId.clear();
        m_waitingCJobJobId.clear();
        if (m_cjobEnabled) {
            appendLog(QStringLiteral("Lost the connection to C-Job. The queued jobs are submitted again when it is back."));
        }
        Q_EMIT cjobConnectedChanged();
    });
    connect(m_cjobSocket, &QLocalSocket::readyRead, this, &StitchController::onCJobReadyRead);

    m_cjobSocket->connectToServer(QStringLiteral("C-Job"));
}

void StitchController::disconnectFromCJobServer()
{
    if (QLocalSocket *socket = std::exchange(m_cjobSocket, nullptr)) {
        socket->close();
        delete socket;
    }
    m_currentCJobJobId.clear();
    m_waitingCJobJobId.clear();
    Q_EMIT cjobConnectedChanged();
}

void StitchController::sendRegisterInstance()
{
    QJsonObject json;
    json[QStringLiteral("type")] = QStringLiteral("register_instance");
    json[QStringLiteral("instance_id")] = QString(QCoreApplication::applicationName() + QLatin1Char('-') + QString::number(QRandomGenerator::global()->generate()));
    sendJsonToCJob(json);
}

void StitchController::sendCompleteJob(const QString &jobId, const QString &status)
{
    QJsonObject json;
    json[QStringLiteral("type")] = QStringLiteral("complete_job");
    json[QStringLiteral("job_id")] = jobId;
    json[QStringLiteral("status")] = status;
    sendJsonToCJob(json);
}

void StitchController::sendJsonToCJob(const QJsonObject &json)
{
    if (!isCJobConnected()) {
        return;
    }

    QJsonDocument doc(json);
    QByteArray data = doc.toJson(QJsonDocument::Compact);
    data.append('\n');
    m_cjobSocket->write(data);
}

void StitchController::onCJobReadyRead()
{
    m_cjobBuffer += m_cjobSocket->readAll();

    qsizetype newline = m_cjobBuffer.indexOf('\n');
    while (newline >= 0) {
        const QByteArray message = m_cjobBuffer.left(newline).trimmed();
        m_cjobBuffer.remove(0, newline + 1);
        if (!message.isEmpty()) {
            processCJobMessage(message);
        }
        newline = m_cjobBuffer.indexOf('\n');
    }
}

void StitchController::processCJobMessage(const QByteArray &message)
{
    qCDebug(cjobClient) << "Received from C-Job:" << message;

    QJsonDocument doc = QJsonDocument::fromJson(message);
    if (!doc.isObject()) {
        qCWarning(cjobClient) << "Invalid JSON message";
        return;
    }

    QJsonObject obj = doc.object();
    QString type = obj[QStringLiteral("type")].toString();

    if (type == QLatin1String("launch_job")) {
        const QString jobId = obj[QStringLiteral("job_id")].toString();
        if (jobId.isEmpty()) {
            return;
        }
        qCInfo(cjobClient) << "Received launch command from C-Job for job:" << jobId;

        if (running()) {
            // C-Job runs one job at a time, so it waits for this one meanwhile
            m_waitingCJobJobId = jobId;
            appendLog(QStringLiteral("Queue job '%1' was started by C-Job and waits for the current run to finish.")
                .arg(retrieveStoredJob(jobId).jobName));
            return;
        }
        launchCJobJob(jobId);
    } else if (type == QLatin1String("job_complete")) {
        QString jobId = obj[QStringLiteral("job_id")].toString();
        qCInfo(cjobClient) << "Job completed in C-Job:" << jobId;
        
        // Clean up stored job parameters after completion
        m_storedJobs.remove(jobId);
    }
}

void StitchController::launchCJobJob(const QString &jobId)
{
    // A job ID this instance never queued has no stored settings. Rendering it with
    // whatever the UI currently shows would produce the wrong output, so refuse it
    const JobInfo storedParams = retrieveStoredJob(jobId);
    if (storedParams.jobId.isEmpty()) {
        appendLog(QStringLiteral("C-Job asked to launch unknown job %1; refused.").arg(jobId));
        sendCompleteJob(jobId, QStringLiteral("failed"));
        return;
    }

    qCInfo(cjobClient) << "Launching stored job:" << storedParams.jobName;
    const QString queueJobId = queueIndexOf(jobId) >= 0 ? jobId : QString();
    startJob(storedParams, false, queueJobId, jobId);
}

void StitchController::setCJobEnabled(bool enabled)
{
    if (m_cjobEnabled == enabled) {
        return;
    }

    m_cjobEnabled = enabled;

    if (m_cjobEnabled) {
        cancelEditingInternalQueueJob();
        setInternalQueueRunning(false);  // C-Job starts the jobs from now on
        connectToCJobServer();
        if (!isCJobConnected()) {
            appendLog(QStringLiteral("C-Job is not running. The queued jobs are submitted when it starts."));
        }
        m_cjobReconnectTimer.start();
    } else {
        m_cjobReconnectTimer.stop();
        disconnectFromCJobServer();
    }

    Q_EMIT cjobEnabledChanged();
}

int StitchController::queueSize() const
{
    return m_queue.size();
}

QStringList StitchController::queuedJobs() const
{
    QStringList jobs;
    for (const JobInfo &info : m_queue) {
        jobs << info.jobId;
    }
    return jobs;
}

bool StitchController::isCJobConnected() const
{
    return m_cjobSocket && m_cjobSocket->state() == QLocalSocket::ConnectedState;
}

QString StitchController::generateJobName() const
{
    // Use the output name (filename stem) as the primary identifier
    QString jobStem = m_outputName.trimmed().isEmpty() ? QStringLiteral("stitched") : m_outputName;
    
    const int frameCount = expectedFrameCount();
    return QString(QStringLiteral("%1 - %2 frames @ %3x%4"))
        .arg(jobStem)
        .arg(frameCount)
        .arg(m_cubemapResolution)
        .arg(m_cubemapResolution);
}

StitchController::JobInfo StitchController::currentJobInfo() const
{
    JobInfo info;
    info.jobName = generateJobName();
    info.progressTotal = expectedFrameCount();
    info.leftFace = m_leftFace;
    info.rightFace = m_rightFace;
    info.topFace = m_topFace;
    info.bottomFace = m_bottomFace;
    info.rightLeftFace = m_rightLeftFace;
    info.rightRightFace = m_rightRightFace;
    info.rightTopFace = m_rightTopFace;
    info.rightBottomFace = m_rightBottomFace;
    info.outputDirectory = m_outputDirectory;
    info.outputName = m_outputName;
    info.stereo = m_stereo;
    info.stereoEye = m_stereoEye;
    info.alpha = m_alpha;
    info.fxaa = m_fxaa;
    info.cubic = m_cubic;
    info.fisheyeFov = m_fisheyeFov;
    info.eyeSeparation = m_eyeSeparation;
    info.domeDiameter = m_domeDiameter;
    info.resolution = m_resolution;
    info.cubemapResolution = m_cubemapResolution;
    info.format = m_format;
    info.compression = m_compression;
    info.quality = m_quality;
    info.loadingThreads = m_loadingThreads;
    info.encodingThreads = m_encodingThreads;
    info.startIndex = m_startIndex;
    info.stopIndex = m_stopIndex;
    info.outputStartIndex = m_outputStartIndex;
    info.steps = m_steps;
    info.customFrameList = m_customFrameList;
    info.numberingFrameList = m_numberingFrameList;
    info.loadTextureAttemptsMax = m_loadTextureAttemptsMax;
    info.loadTextureAttemptsSleep = m_loadTextureAttemptsSleep;
    info.leftRotation = m_leftRotation;
    info.rightRotation = m_rightRotation;
    info.topRotation = m_topRotation;
    info.bottomRotation = m_bottomRotation;
    return info;
}

QJsonObject StitchController::jobInfoToJson(const JobInfo &info)
{
    QJsonObject json;
    json[QStringLiteral("jobId")] = info.jobId;
    json[QStringLiteral("instanceId")] = info.instanceId;
    json[QStringLiteral("jobName")] = info.jobName;
    json[QStringLiteral("leftFace")] = info.leftFace;
    json[QStringLiteral("rightFace")] = info.rightFace;
    json[QStringLiteral("topFace")] = info.topFace;
    json[QStringLiteral("bottomFace")] = info.bottomFace;
    json[QStringLiteral("rightLeftFace")] = info.rightLeftFace;
    json[QStringLiteral("rightRightFace")] = info.rightRightFace;
    json[QStringLiteral("rightTopFace")] = info.rightTopFace;
    json[QStringLiteral("rightBottomFace")] = info.rightBottomFace;
    json[QStringLiteral("outputDirectory")] = info.outputDirectory;
    json[QStringLiteral("outputName")] = info.outputName;
    json[QStringLiteral("stereo")] = info.stereo;
    json[QStringLiteral("stereoEye")] = info.stereoEye;
    json[QStringLiteral("alpha")] = info.alpha;
    json[QStringLiteral("fxaa")] = info.fxaa;
    json[QStringLiteral("cubic")] = info.cubic;
    json[QStringLiteral("fisheyeFov")] = info.fisheyeFov;
    json[QStringLiteral("eyeSeparation")] = info.eyeSeparation;
    json[QStringLiteral("domeDiameter")] = info.domeDiameter;
    json[QStringLiteral("resolution")] = info.resolution;
    json[QStringLiteral("cubemapResolution")] = info.cubemapResolution;
    json[QStringLiteral("msaa")] = 1;  // Not used any more, but version 1.1 can't open a queue without it
    json[QStringLiteral("format")] = info.format;
    json[QStringLiteral("compression")] = info.compression;
    json[QStringLiteral("quality")] = info.quality;
    json[QStringLiteral("loadingThreads")] = info.loadingThreads;
    json[QStringLiteral("encodingThreads")] = info.encodingThreads;
    json[QStringLiteral("startIndex")] = info.startIndex;
    json[QStringLiteral("stopIndex")] = info.stopIndex;
    json[QStringLiteral("outputStartIndex")] = info.outputStartIndex;
    json[QStringLiteral("steps")] = info.steps;
    json[QStringLiteral("customFrameList")] = info.customFrameList;
    if (!info.numberingFrameList.isEmpty()) {
        json[QStringLiteral("numberingFrameList")] = info.numberingFrameList;
    }
    json[QStringLiteral("loadTextureAttemptsMax")] = info.loadTextureAttemptsMax;
    json[QStringLiteral("loadTextureAttemptsSleep")] = info.loadTextureAttemptsSleep;
    json[QStringLiteral("leftRotation")] = info.leftRotation;
    json[QStringLiteral("rightRotation")] = info.rightRotation;
    json[QStringLiteral("topRotation")] = info.topRotation;
    json[QStringLiteral("bottomRotation")] = info.bottomRotation;
    return json;
}

bool StitchController::jobInfoFromJson(const QJsonObject &json, JobInfo *info, QString *error)
{
    auto fail = [error](const QString &message) {
        if (error) {
            *error = message;
        }
        return false;
    };
    auto stringValue = [&json, &fail](const char *key, QString *value) {
        const QJsonValue jsonValue = json.value(QLatin1String(key));
        if (!jsonValue.isString()) {
            return fail(QStringLiteral("'%1' must be a string").arg(QLatin1String(key)));
        }
        *value = jsonValue.toString();
        return true;
    };
    auto boolValue = [&json, &fail](const char *key, bool *value) {
        const QJsonValue jsonValue = json.value(QLatin1String(key));
        if (!jsonValue.isBool()) {
            return fail(QStringLiteral("'%1' must be a boolean").arg(QLatin1String(key)));
        }
        *value = jsonValue.toBool();
        return true;
    };
    auto intValue = [&json, &fail](const char *key, int *value) {
        const QJsonValue jsonValue = json.value(QLatin1String(key));
        if (!jsonValue.isDouble() || !qIsFinite(jsonValue.toDouble()) || jsonValue.toInt() != jsonValue.toDouble()) {
            return fail(QStringLiteral("'%1' must be an integer").arg(QLatin1String(key)));
        }
        *value = jsonValue.toInt();
        return true;
    };
    auto doubleValue = [&json, &fail](const char *key, double *value) {
        const QJsonValue jsonValue = json.value(QLatin1String(key));
        if (!jsonValue.isDouble() || !qIsFinite(jsonValue.toDouble())) {
            return fail(QStringLiteral("'%1' must be a number").arg(QLatin1String(key)));
        }
        *value = jsonValue.toDouble();
        return true;
    };

    JobInfo parsed;
    if (!stringValue("jobId", &parsed.jobId) || !stringValue("instanceId", &parsed.instanceId)
        || !stringValue("jobName", &parsed.jobName)
        || !stringValue("leftFace", &parsed.leftFace) || !stringValue("rightFace", &parsed.rightFace)
        || !stringValue("topFace", &parsed.topFace) || !stringValue("bottomFace", &parsed.bottomFace)
        || !stringValue("rightLeftFace", &parsed.rightLeftFace) || !stringValue("rightRightFace", &parsed.rightRightFace)
        || !stringValue("rightTopFace", &parsed.rightTopFace) || !stringValue("rightBottomFace", &parsed.rightBottomFace)
        || !stringValue("outputDirectory", &parsed.outputDirectory) || !stringValue("outputName", &parsed.outputName)
        || !boolValue("stereo", &parsed.stereo) || !stringValue("stereoEye", &parsed.stereoEye)
        || !boolValue("alpha", &parsed.alpha) || !boolValue("fxaa", &parsed.fxaa) || !boolValue("cubic", &parsed.cubic)
        || !doubleValue("fisheyeFov", &parsed.fisheyeFov) || !doubleValue("eyeSeparation", &parsed.eyeSeparation)
        || !doubleValue("domeDiameter", &parsed.domeDiameter) || !intValue("resolution", &parsed.resolution)
        || !intValue("cubemapResolution", &parsed.cubemapResolution)
        || !stringValue("format", &parsed.format) || !intValue("compression", &parsed.compression)
        || !intValue("quality", &parsed.quality) || !intValue("loadingThreads", &parsed.loadingThreads)
        || !intValue("encodingThreads", &parsed.encodingThreads) || !intValue("startIndex", &parsed.startIndex)
        || !intValue("stopIndex", &parsed.stopIndex) || !intValue("outputStartIndex", &parsed.outputStartIndex)
        || !intValue("steps", &parsed.steps) || !stringValue("customFrameList", &parsed.customFrameList)
        || !intValue("loadTextureAttemptsMax", &parsed.loadTextureAttemptsMax)
        || !intValue("loadTextureAttemptsSleep", &parsed.loadTextureAttemptsSleep)
        || !intValue("leftRotation", &parsed.leftRotation) || !intValue("rightRotation", &parsed.rightRotation)
        || !intValue("topRotation", &parsed.topRotation) || !intValue("bottomRotation", &parsed.bottomRotation)) {
        return false;
    }

    if (parsed.stereoEye != QStringLiteral("both") && parsed.stereoEye != QStringLiteral("left") && parsed.stereoEye != QStringLiteral("right")) {
        return fail(QStringLiteral("'stereoEye' must be 'both', 'left', or 'right'"));
    }
    if (normalizedFormat(parsed.format) != parsed.format || parsed.fisheyeFov < 1.0 || parsed.fisheyeFov > 360.0
        || parsed.eyeSeparation < 0.0 || parsed.eyeSeparation > 2.0 || parsed.domeDiameter <= 0.0
        || parsed.resolution <= 0 || parsed.cubemapResolution <= 0 || parsed.compression < 0
        || parsed.quality < 0 || parsed.quality > 100 || parsed.loadingThreads <= 0 || parsed.encodingThreads <= 0
        || parsed.steps <= 0 || parsed.loadTextureAttemptsMax < 0 || parsed.loadTextureAttemptsSleep < 0
        || clampedRotation(parsed.leftRotation) != parsed.leftRotation || clampedRotation(parsed.rightRotation) != parsed.rightRotation
        || clampedRotation(parsed.topRotation) != parsed.topRotation || clampedRotation(parsed.bottomRotation) != parsed.bottomRotation) {
        return fail(QStringLiteral("job contains an unsupported setting value"));
    }
    parsed.numberingFrameList = json.value(QStringLiteral("numberingFrameList")).toString();  // Only in jobs with failed frames

    *info = parsed;
    return true;
}

void StitchController::applyJobInfo(const JobInfo &info)
{
    const bool wasApplying = m_applyingApplicationSettings;
    m_applyingApplicationSettings = true;
    setLeftFace(info.leftFace);
    setRightFace(info.rightFace);
    setTopFace(info.topFace);
    setBottomFace(info.bottomFace);
    setRightLeftFace(info.rightLeftFace);
    setRightRightFace(info.rightRightFace);
    setRightTopFace(info.rightTopFace);
    setRightBottomFace(info.rightBottomFace);
    setOutputDirectory(info.outputDirectory);
    setOutputName(info.outputName);
    setStereo(info.stereo);
    setStereoEye(info.stereoEye);
    setAlpha(info.alpha);
    setFxaa(info.fxaa);
    setCubic(info.cubic);
    setFisheyeFov(info.fisheyeFov);
    setEyeSeparation(info.eyeSeparation);
    setDomeDiameter(info.domeDiameter);
    setResolution(info.resolution);
    setCubemapResolution(info.cubemapResolution);
    setFormat(info.format);
    setCompression(info.compression);
    setQuality(info.quality);
    setLoadingThreads(info.loadingThreads);
    setEncodingThreads(info.encodingThreads);
    setStartIndex(info.startIndex);
    setStopIndex(info.stopIndex);
    setOutputStartIndex(info.outputStartIndex);
    setSteps(info.steps);
    setCustomFrameList(info.customFrameList);
    m_numberingFrameList = info.numberingFrameList;  // After the settings above, which clear it
    setLoadTextureAttemptsMax(info.loadTextureAttemptsMax);
    setLoadTextureAttemptsSleep(info.loadTextureAttemptsSleep);
    setLeftRotation(info.leftRotation);
    setRightRotation(info.rightRotation);
    setTopRotation(info.topRotation);
    setBottomRotation(info.bottomRotation);
    m_applyingApplicationSettings = wasApplying;
    emitCommandSignals();
    // Refresh the sequence status line only; the job's own range and resolutions are kept
    if (!firstSequencePath().isEmpty()) {
        indexSequence(false);
    }
}

bool StitchController::canEditInternalQueue() const
{
    return !m_cjobEnabled && !running();
}

bool StitchController::saveInternalQueue(const QString &path)
{
    const QString filePath = normalizedPath(path);
    if (filePath.isEmpty()) {
        appendLog(QStringLiteral("Cannot save queue: no file path was selected."));
        return false;
    }
    if (!canEditInternalQueue() || m_editingInternalQueueIndex >= 0) {
        appendLog(QStringLiteral("Cannot save queue while stitching, editing a job, or using C-Job."));
        return false;
    }

    QJsonArray jobs;
    for (const JobInfo &job : m_queue) {
        jobs.append(jobInfoToJson(job));
    }

    QJsonObject root;
    root[QStringLiteral("format")] = QStringLiteral("c-stitch-internal-queue");
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("jobs")] = jobs;

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)) {
        appendLog(QStringLiteral("Cannot save queue to '%1': %2").arg(filePath, file.errorString()));
        return false;
    }
    if (file.write(QJsonDocument(root).toJson(QJsonDocument::Indented)) < 0) {
        appendLog(QStringLiteral("Cannot write queue to '%1': %2").arg(filePath, file.errorString()));
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        appendLog(QStringLiteral("Cannot finish saving queue to '%1': %2").arg(filePath, file.errorString()));
        return false;
    }

    appendLog(QStringLiteral("Saved %1 queue job(s) to '%2'.").arg(m_queue.size()).arg(filePath));
    return true;
}

bool StitchController::loadInternalQueue(const QString &path)
{
    const QString filePath = normalizedPath(path);
    if (filePath.isEmpty()) {
        appendLog(QStringLiteral("Cannot load queue: no file path was selected."));
        return false;
    }
    if (!canEditInternalQueue() || m_editingInternalQueueIndex >= 0) {
        appendLog(QStringLiteral("Cannot load queue while stitching, editing a job, or using C-Job."));
        return false;
    }

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        appendLog(QStringLiteral("Cannot open queue file '%1': %2").arg(filePath, file.errorString()));
        return false;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        appendLog(QStringLiteral("Cannot load queue file '%1': invalid JSON (%2).").arg(filePath, parseError.errorString()));
        return false;
    }

    const QJsonObject root = document.object();
    if (root.value(QStringLiteral("format")).toString() != QStringLiteral("c-stitch-internal-queue")
        || root.value(QStringLiteral("version")).toInt(-1) != 1 || !root.value(QStringLiteral("jobs")).isArray()) {
        appendLog(QStringLiteral("Cannot load queue file '%1': unsupported queue file format or version.").arg(filePath));
        return false;
    }

    QVector<JobInfo> loadedQueue;
    QSet<QString> jobIds;
    const QJsonArray jobs = root.value(QStringLiteral("jobs")).toArray();
    loadedQueue.reserve(jobs.size());
    for (qsizetype index = 0; index < jobs.size(); ++index) {
        if (!jobs.at(index).isObject()) {
            appendLog(QStringLiteral("Cannot load queue file '%1': job %2 is not an object.").arg(filePath).arg(index + 1));
            return false;
        }
        JobInfo job;
        QString error;
        if (!jobInfoFromJson(jobs.at(index).toObject(), &job, &error)) {
            appendLog(QStringLiteral("Cannot load queue file '%1': job %2 %3.").arg(filePath).arg(index + 1, 0).arg(error));
            return false;
        }
        if (job.jobId.isEmpty() || jobIds.contains(job.jobId)) {
            job.jobId = QStringLiteral("job-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces).remove(QLatin1Char('-')));
        }
        jobIds.insert(job.jobId);
        job.status = QStringLiteral("Pending");
        job.progressCompleted = 0;
        job.progressTotal = 0;
        loadedQueue.append(job);
    }

    m_queue = std::move(loadedQueue);
    m_storedJobs.clear();
    for (const JobInfo &job : m_queue) {
        m_storedJobs.insert(job.jobId, job);
    }
    const bool internalQueueWasRunning = m_internalQueueRunning;
    m_internalQueueRunning = false;
    m_editingInternalQueueIndex = -1;

    if (internalQueueWasRunning) {
        Q_EMIT internalQueueRunningChanged();
    }
    Q_EMIT runningJobIndexChanged();
    Q_EMIT editingInternalQueueIndexChanged();
    Q_EMIT internalQueueChanged();
    Q_EMIT queueChanged();
    appendLog(QStringLiteral("Loaded %1 queue job(s) from '%2'.").arg(m_queue.size()).arg(filePath));
    return true;
}

void StitchController::queueJob()
{
    enqueueJob(currentJobInfo());
}

void StitchController::enqueueJob(JobInfo info)
{
    // Generate a unique random job ID (UUID-style) for generic identification
    const QString jobId = QStringLiteral("job-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces).remove(QLatin1Char('-')));
    const QString jobName = jobDisplayName(info);

    // Store the full JobInfo with all parameters locally keyed by job ID
    info.jobId = jobId;
    info.jobName = jobName;
    info.progressTotal = expectedFrameCount(info);
    info.instanceId = QCoreApplication::applicationName() + QLatin1Char('-') + QString::number(QRandomGenerator::global()->generate());
    info.status = QStringLiteral("Pending");
    info.progressCompleted = 0;

    // Store full job parameters locally keyed by unique job ID
    // This allows retrieval when C-Job sends a launch command with just the job ID
    m_storedJobs[jobId] = info;

    // Add to internal queue (display only, not used for parameter storage)
    m_queue.append(info);

    qCInfo(cjobClient) << "Job queued:" << jobName << "(ID:" << jobId << ", total frames:" << info.progressTotal << ")";

    Q_EMIT internalQueueChanged();
    Q_EMIT queueChanged();
    Q_EMIT progressChanged();  // For UI updates

    // If C-Job is enabled, submit to server (only job ID + name). Without a connection the job is
    // submitted when there is one
    if (isCJobConnected()) {
        submitToCJob(jobId);
    }
}

void StitchController::reorderInternalQueue(int start, int destination)
{
    if (start < 0 || start >= m_queue.size() || destination < 0 || destination >= m_queue.size() || start == destination) {
        return;
    }

    // Move the job from 'start' position to 'destination' position in internal queue
    const JobInfo job = m_queue.takeAt(start);
    const int insertPos = qMin(destination, m_queue.size());
    m_queue.insert(insertPos, job);

    qCDebug(cjobClient) << "Reordered internal queue: moved item" << start << "to" << destination;
    
    // Emit both signals to ensure QML ListView updates properly
    Q_EMIT internalQueueChanged();
    Q_EMIT runningJobIndexChanged();
}

void StitchController::removeJobFromInternalQueue(int index)
{
    if (index < 0 || index >= m_queue.size()) {
        return;
    }

    // Only allow removing from queue if not currently running
    if (running()) {
        qCWarning(cjobClient) << "Cannot remove job while a stitch is running";
        return;
    }

    const JobInfo removedJob = m_queue.takeAt(index);

    if (m_editingInternalQueueIndex == index) {
        cancelEditingInternalQueueJob();
    } else if (m_editingInternalQueueIndex > index) {
        --m_editingInternalQueueIndex;
        Q_EMIT editingInternalQueueIndexChanged();
    }
    
    // Also remove stored parameters for this job
    m_storedJobs.remove(removedJob.jobId);
    
    qCInfo(cjobClient) << "Removed job from internal queue at index" << index << "(ID:" << removedJob.jobId << ")";
    
    Q_EMIT internalQueueChanged();
}

bool StitchController::editInternalQueueJob(int index)
{
    if (!canEditInternalQueue() || index < 0 || index >= m_queue.size()) {
        return false;
    }

    applyJobInfo(m_queue.at(index));
    if (m_editingInternalQueueIndex != index) {
        m_editingInternalQueueIndex = index;
        Q_EMIT editingInternalQueueIndexChanged();
    }
    return true;
}

bool StitchController::saveEditedInternalQueueJob()
{
    if (!canEditInternalQueue() || m_editingInternalQueueIndex < 0 || m_editingInternalQueueIndex >= m_queue.size()) {
        return false;
    }

    const JobInfo previous = m_queue.at(m_editingInternalQueueIndex);
    JobInfo updated = currentJobInfo();
    updated.jobId = previous.jobId;
    updated.instanceId = previous.instanceId;
    updated.status = QStringLiteral("Pending");
    updated.progressCompleted = 0;
    m_queue[m_editingInternalQueueIndex] = updated;
    m_storedJobs[updated.jobId] = updated;

    cancelEditingInternalQueueJob();
    Q_EMIT internalQueueChanged();
    Q_EMIT queueChanged();
    return true;
}

void StitchController::cancelEditingInternalQueueJob()
{
    if (m_editingInternalQueueIndex < 0) {
        return;
    }

    m_editingInternalQueueIndex = -1;
    Q_EMIT editingInternalQueueIndexChanged();
}

bool StitchController::submitToCJob(const QString &jobId)
{
    if (!isCJobConnected()) {
        qCWarning(cjobClient) << "Cannot submit to C-Job: not connected";
        return false;
    }

    QJsonObject json;
    json[QStringLiteral("type")] = QStringLiteral("submit_job");
    json[QStringLiteral("instance_id")] = QString(QCoreApplication::applicationName() + QLatin1Char('-') + QString::number(QRandomGenerator::global()->generate()));
    json[QStringLiteral("job_id")] = jobId;
    const JobInfo job = m_storedJobs.value(jobId);
    json[QStringLiteral("job_name")] = job.jobName.isEmpty() ? generateJobName() : job.jobName;

    sendJsonToCJob(json);
    qCInfo(cjobClient) << "Submitted job to C-Job:" << jobId << "(" << json.value(QStringLiteral("job_name")).toString() << ")";
    return true;
}

void StitchController::launchNextFromQueue()
{
    const int index = nextPendingQueueIndex();
    if (index < 0) {
        qCWarning(cjobClient) << "No pending jobs in queue";
        return;
    }
    launchJobAtQueueIndex(index);
}

void StitchController::setInternalQueueRunning(bool running)
{
    if (m_internalQueueRunning == running) {
        return;
    }

    m_internalQueueRunning = running;

    // Starting the queue retries jobs that failed or were aborted earlier
    if (running) {
        bool statusChanged = false;
        for (JobInfo &job : m_queue) {
            if (job.status != QStringLiteral("Pending") && job.jobId != m_runningQueueJobId) {
                job.status = QStringLiteral("Pending");
                statusChanged = true;
            }
        }
        if (statusChanged) {
            Q_EMIT internalQueueChanged();
        }
    }

    qCInfo(cjobClient) << "Internal queue running state changed to:" << running;
    appendLog(QStringLiteral("Internal queue %1").arg(running ? QStringLiteral("started") : QStringLiteral("paused")));

    Q_EMIT internalQueueRunningChanged();

    // If starting the queue and no job is processing, try to start next
    if (running && nextPendingQueueIndex() >= 0 && !this->running()) {
        launchNextFromQueue();
    }
}

void StitchController::launchJobAtQueueIndex(int index)
{
    if (index < 0 || index >= m_queue.size()) {
        qCWarning(cjobClient) << "Invalid queue index:" << index;
        return;
    }

    if (running()) {
        qCWarning(cjobClient) << "Cannot launch job while a stitch is running";
        return;
    }

    // The job runs with its own stored settings; the settings shown in the UI are not touched
    const JobInfo info = m_queue.at(index);
    qCInfo(cjobClient) << "Launching queued job at index" << index << ":" << info.jobId;
    startJob(info, false, info.jobId);
}

QStringList StitchController::internalQueuedJobs() const
{
    QStringList jobs;
    for (const JobInfo &info : m_queue) {
        jobs << jobDisplayName(info);
    }
    return jobs;
}

QString StitchController::jobDisplayName(const JobInfo &job)
{
    // Use the pre-generated job name if available, otherwise generate from parameters
    if (!job.jobName.isEmpty()) {
        return job.jobName;
    }
    const QString stemFilename = job.outputName.trimmed().isEmpty() ? QStringLiteral("stitched") : job.outputName;
    return QStringLiteral("%1 - %2 frames @ %3x%4")
        .arg(stemFilename)
        .arg(expectedFrameCount(job))
        .arg(job.cubemapResolution)
        .arg(job.cubemapResolution);
}

QStringList StitchController::internalQueueStatuses() const
{
    QStringList statuses;
    statuses.reserve(m_queue.size());
    for (const JobInfo &info : m_queue) {
        statuses << (info.status.isEmpty() ? QStringLiteral("Pending") : info.status);
    }
    return statuses;
}

// ============= Recent Jobs =============

QString StitchController::recentJobsFilePath()
{
    QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dataDir.isEmpty()) {
        dataDir = QCoreApplication::applicationDirPath();
    }
    return QDir(dataDir).filePath(QStringLiteral("recent-jobs.json"));
}

QJsonObject StitchController::jobSettingsJson(const JobInfo &info)
{
    // The settings that define what a run produces; identifiers and display names are left out,
    // so re-running the same settings is recognized as the same recent job
    QJsonObject json = jobInfoToJson(info);
    json.remove(QStringLiteral("jobId"));
    json.remove(QStringLiteral("instanceId"));
    json.remove(QStringLiteral("jobName"));
    return json;
}

void StitchController::recordRecentJob(const JobInfo &job)
{
    RecentJob entry;
    entry.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    entry.startedAt = QDateTime::currentDateTime();
    entry.status = QStringLiteral("Running");
    entry.job = job;
    entry.job.jobName = jobDisplayName(job);
    entry.job.jobId.clear();
    entry.job.instanceId.clear();
    entry.job.status.clear();
    entry.job.progressCompleted = 0;
    entry.job.progressTotal = expectedFrameCount(job);

    // Running identical settings again moves the entry to the top instead of duplicating it
    const QJsonObject settings = jobSettingsJson(entry.job);
    m_recentJobs.removeIf([&settings](const RecentJob &recent) {
        return jobSettingsJson(recent.job) == settings;
    });
    m_recentJobs.prepend(entry);
    if (m_recentJobs.size() > MaxRecentJobs) {
        m_recentJobs.resize(MaxRecentJobs);
    }
    m_runningRecentId = entry.id;

    saveRecentJobs();
    Q_EMIT recentJobsChanged();
}

void StitchController::finishRecentJob(const QString &status)
{
    if (m_runningRecentId.isEmpty()) {
        return;
    }
    const QString id = std::exchange(m_runningRecentId, QString());
    for (RecentJob &recent : m_recentJobs) {
        if (recent.id == id) {
            recent.status = status;
            saveRecentJobs();
            Q_EMIT recentJobsChanged();
            return;
        }
    }
}

void StitchController::loadRecentJobs()
{
    const QString filePath = recentJobsFilePath();
    QFile file(filePath);
    if (!file.exists()) {
        return;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        appendLog(QStringLiteral("Cannot open recent jobs file '%1': %2").arg(filePath, file.errorString()));
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    const QJsonObject root = document.object();
    if (parseError.error != QJsonParseError::NoError || !document.isObject()
        || root.value(QStringLiteral("format")).toString() != RecentJobsFormat
        || root.value(QStringLiteral("version")).toInt(-1) != RecentJobsVersion
        || !root.value(QStringLiteral("jobs")).isArray()) {
        appendLog(QStringLiteral("Ignoring recent jobs file '%1': unsupported or invalid content.").arg(filePath));
        return;
    }

    QVector<RecentJob> loaded;
    int skipped = 0;
    const QJsonArray jobs = root.value(QStringLiteral("jobs")).toArray();
    for (const QJsonValue &value : jobs) {
        const QJsonObject object = value.toObject();
        RecentJob entry;
        entry.id = object.value(QStringLiteral("id")).toString();
        entry.startedAt = QDateTime::fromString(object.value(QStringLiteral("startedAt")).toString(), Qt::ISODate);
        entry.status = object.value(QStringLiteral("status")).toString();
        QString error;
        if (entry.id.isEmpty() || !entry.startedAt.isValid()
            || !jobInfoFromJson(object.value(QStringLiteral("job")).toObject(), &entry.job, &error)) {
            ++skipped;
            continue;
        }
        // A run still marked as running did not finish before C-Stitch was closed
        if (entry.status.isEmpty() || entry.status == QStringLiteral("Running")) {
            entry.status = QStringLiteral("Interrupted");
        }
        loaded.append(entry);
        if (loaded.size() >= MaxRecentJobs) {
            break;
        }
    }
    if (skipped > 0) {
        appendLog(QStringLiteral("Skipped %1 invalid recent job(s) in '%2'.").arg(skipped).arg(filePath));
    }

    m_recentJobs = std::move(loaded);
    Q_EMIT recentJobsChanged();
}

void StitchController::saveRecentJobs()
{
    QJsonArray jobs;
    for (const RecentJob &recent : std::as_const(m_recentJobs)) {
        QJsonObject object;
        object[QStringLiteral("id")] = recent.id;
        object[QStringLiteral("startedAt")] = recent.startedAt.toString(Qt::ISODate);
        object[QStringLiteral("status")] = recent.status;
        object[QStringLiteral("job")] = jobInfoToJson(recent.job);
        jobs.append(object);
    }

    QJsonObject root;
    root[QStringLiteral("format")] = RecentJobsFormat;
    root[QStringLiteral("version")] = RecentJobsVersion;
    root[QStringLiteral("jobs")] = jobs;

    const QString filePath = recentJobsFilePath();
    QDir().mkpath(QFileInfo(filePath).absolutePath());
    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)
        || file.write(QJsonDocument(root).toJson(QJsonDocument::Indented)) < 0
        || !file.commit()) {
        appendLog(QStringLiteral("Cannot save recent jobs to '%1': %2").arg(filePath, file.errorString()));
    }
}

QVariantList StitchController::recentJobs() const
{
    QVariantList list;
    list.reserve(m_recentJobs.size());
    for (const RecentJob &recent : m_recentJobs) {
        const JobInfo &job = recent.job;
        QString frames = job.customFrameList.trimmed().isEmpty()
            ? QStringLiteral("%1..%2 (step %3)").arg(job.startIndex).arg(job.stopIndex).arg(job.steps)
            : job.customFrameList;
        if (frames.size() > 200) {
            frames = frames.left(200) + QStringLiteral("...");
        }
        const QString firstInput = job.stereo && job.stereoEye == QStringLiteral("right") ? job.rightLeftFace : job.leftFace;
        const QString mode = job.stereo ? QStringLiteral("Stereo (%1)").arg(job.stereoEye) : QStringLiteral("Mono");

        QVariantMap item;
        item[QStringLiteral("name")] = jobDisplayName(job);
        item[QStringLiteral("startedAt")] = recent.startedAt.toString(QStringLiteral("yyyy-MM-dd HH:mm"));
        item[QStringLiteral("status")] = recent.status;
        item[QStringLiteral("details")] = QStringLiteral("Input: %1\nOutput: %2\nFrames: %3\n%4, %5x%5 px fisheye, %6")
            .arg(firstInput, QDir::toNativeSeparators(QDir(job.outputDirectory).filePath(job.outputName)), frames, mode)
            .arg(job.resolution)
            .arg(job.format);
        list.append(item);
    }
    return list;
}

bool StitchController::loadRecentJob(int index)
{
    if (index < 0 || index >= m_recentJobs.size()) {
        return false;
    }
    if (m_editingInternalQueueIndex >= 0) {
        appendLog(QStringLiteral("Save or cancel the queue job being edited before loading a recent job."));
        return false;
    }
    const JobInfo job = m_recentJobs.at(index).job;
    applyJobInfo(job);
    appendLog(QStringLiteral("Loaded settings from recent job '%1'.").arg(jobDisplayName(job)));
    return true;
}

bool StitchController::runRecentJob(int index)
{
    if (index < 0 || index >= m_recentJobs.size()) {
        return false;
    }
    // Copy: starting the job reorders m_recentJobs
    const JobInfo job = m_recentJobs.at(index).job;
    appendLog(QStringLiteral("Running recent job '%1' again.").arg(jobDisplayName(job)));
    return startJob(job, false);
}

bool StitchController::queueRecentJob(int index)
{
    if (index < 0 || index >= m_recentJobs.size()) {
        return false;
    }
    const JobInfo job = m_recentJobs.at(index).job;
    enqueueJob(job);
    appendLog(QStringLiteral("Queued recent job '%1'.").arg(jobDisplayName(job)));
    return true;
}

void StitchController::removeRecentJob(int index)
{
    if (index < 0 || index >= m_recentJobs.size()) {
        return;
    }
    if (m_recentJobs.at(index).id == m_runningRecentId) {
        m_runningRecentId.clear();
    }
    m_recentJobs.remove(index);
    saveRecentJobs();
    Q_EMIT recentJobsChanged();
}

void StitchController::clearRecentJobs()
{
    if (m_recentJobs.isEmpty()) {
        return;
    }
    m_recentJobs.clear();
    m_runningRecentId.clear();
    saveRecentJobs();
    Q_EMIT recentJobsChanged();
}
