/*
 * SPDX-FileCopyrightText:
 * 2026 Erik Sundén
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "stitchnode.h"

#include "stitchwuffs.h"
#include "utils/longpath.h"

#include <sgct/commandline.h>
#include <sgct/config.h>
#include <sgct/engine.h>
#include <sgct/image.h>
#include <sgct/opengl.h>
#include <sgct/projection/fisheye.h>
#include <sgct/projection/nonlinearprojection.h>
#include <sgct/shadermanager.h>
#include <sgct/texturemanager.h>
#include <sgct/user.h>
#include <sgct/viewport.h>
#include <sgct/window.h>

#include <png.h>
#include <stb_image_write.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

struct RgbaImage {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> pixels;
};

enum class EyeMode {
    Mono,
    Left,
    Right
};

constexpr double MaxFourFaceFisheyeFov = 180.0;
constexpr int ExitCodeFramesSkipped = 2;  // Must match ExitCodeFramesSkipped in stitchcontroller.cpp
constexpr std::size_t MaxListedFrames = 1000000;  // Must match MaxCustomFrames in stitchcontroller.cpp

struct StitchJob {
    std::vector<std::filesystem::path> textures;
    std::filesystem::path leftOutput;
    std::filesystem::path rightOutput;
    int start = 0;
    int stop = 0;
    int outputStart = 0;
    int steps = 1;
    std::vector<int> frameIndices;
    std::vector<int> numberingIndices;  // The complete list, when frameIndices is only a part of it
    int loadAttemptsMax = 5;
    int loadAttemptsSleep = 1;
    int rotations[4] = { 0, 0, 0, 0 };
    bool alpha = false;
    bool stereo = false;
    EyeMode eyeMode = EyeMode::Mono;
    bool fxaa = false;
    bool cubic = true;
    double fisheyeFov = 180.0;
    double eyeSeparation = 0.065;
    double domeDiameter = 14.8;
    int resolution = 2048;
    int cubemapResolution = 2048;
    std::string format = "png";
    int compression = 6;
    int quality = 95;
    int loadingThreads = 8;
    int encodingThreads = 8;
    bool verifyOnly = false;
};

struct SequencePattern {
    std::filesystem::path directory;
    std::string prefix;
    std::string suffix;
    int digitCount = 0;
    bool numbered = false;
    bool leadingZero = false;
};

// Tells C-Stitch when a frame is done, which happens on both the render and the encoder threads
class FrameReporter {
public:
    explicit FrameReporter(int totalFrames)
        : m_totalFrames(totalFrames)
    {}

    void saved(int frameIndex)
    {
        std::lock_guard lock(m_mutex);
        printProgressLocked(frameIndex);
    }

    void failed(int frameIndex, const std::string &message)
    {
        std::lock_guard lock(m_mutex);
        m_failedFrames.push_back(frameIndex);
        std::cout << std::format("FailedFrame {} {}\n", frameIndex, message) << std::flush;
        printProgressLocked(frameIndex);
    }

    // Only to be used when all frames are done
    const std::vector<int> &failedFrames() const { return m_failedFrames; }

private:
    void printProgressLocked(int frameIndex)
    {
        std::cout << std::format("Progress {} {} {}\n", ++m_doneFrames, m_totalFrames, frameIndex) << std::flush;
    }

    std::mutex m_mutex;
    const int m_totalFrames = 0;
    int m_doneFrames = 0;
    std::vector<int> m_failedFrames;
};

struct FileSizeObservation {
    std::uintmax_t bytes = 0;
    bool known = false;
};

bool hasValue(const std::vector<std::string> &arguments, std::size_t index)
{
    return index + 1 < arguments.size();
}

int toInt(const std::string &value, int fallback)
{
    try {
        return std::stoi(value);
    }
    catch (...) {
        return fallback;
    }
}

double toDouble(const std::string &value, double fallback)
{
    try {
        return std::stod(value);
    }
    catch (...) {
        return fallback;
    }
}

int normalizeCubemapThreadCount(int value, int fallback)
{
    if (value <= 0) {
        value = fallback;
    }
    value = std::clamp(value, 4, 128);
    return std::max(4, (value / 4) * 4);
}

std::string normalizedFormat(std::string format)
{
    std::ranges::transform(format, format.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    if (format == "jpg") {
        return "jpeg";
    }
    if (format != "png" && format != "jpeg" && format != "tga") {
        return "png";
    }
    return format;
}

std::string extensionForFormat(const std::string &format)
{
    if (format == "jpeg") {
        return ".jpg";
    }
    if (format == "tga") {
        return ".tga";
    }
    return ".png";
}

std::string lowerExtension(std::filesystem::path path)
{
    std::string extension = path.extension().string();
    std::ranges::transform(extension, extension.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return extension;
}

std::filesystem::path ensureOutputExtension(std::filesystem::path path, const std::string &format)
{
    const std::string wantedExtension = extensionForFormat(format);
    if (lowerExtension(path) != wantedExtension) {
        path += wantedExtension;
    }
    return path;
}

std::filesystem::path outputFramePath(const std::filesystem::path &basePath, const StitchJob &job, int outputFrame, int totalFrameCount)
{
    std::filesystem::path path = basePath;
    if (totalFrameCount > 1) {
        std::ostringstream suffix;
        suffix << '_' << std::setw(6) << std::setfill('0') << outputFrame;
        path = basePath.parent_path() / (basePath.filename().string() + suffix.str());
    }
    return ensureOutputExtension(path, job.format);
}

std::filesystem::path outputPathForWindow(const std::filesystem::path &path, int windowId, std::size_t windowCount)
{
    if (windowCount <= 1) {
        return path;
    }

    return path.parent_path() / std::format("{}_win{}{}", path.stem().string(), windowId, path.extension().string());
}

std::string_view eyeModeName(EyeMode eyeMode)
{
    switch (eyeMode) {
        case EyeMode::Left: return "left";
        case EyeMode::Right: return "right";
        case EyeMode::Mono: return "mono";
    }
    return "mono";
}

double activeEyeSeparation(const StitchJob &job)
{
    return job.eyeMode == EyeMode::Mono ? 0.0 : job.eyeSeparation;
}

double offAxisFisheyeOffset(const StitchJob &job)
{
    const double stereoScale = activeEyeSeparation(job) / job.domeDiameter;
    switch (job.eyeMode) {
        case EyeMode::Left: return -stereoScale;
        case EyeMode::Right: return stereoScale;
        case EyeMode::Mono: return 0.0;
    }
    return 0.0;
}

int expectedFrameCount(const StitchJob &job)
{
    if (!job.frameIndices.empty()) {
        return static_cast<int>(job.frameIndices.size());
    }
    const int first = std::min(job.start, job.stop);
    const int last = std::max(job.start, job.stop);
    return ((last - first) / std::max(1, job.steps)) + 1;
}

std::vector<int> buildFrameIndices(const StitchJob &job)
{
    if (!job.frameIndices.empty()) {
        return job.frameIndices;
    }

    std::vector<int> frames;
    const int first = std::min(job.start, job.stop);
    const int last = std::max(job.start, job.stop);
    const int step = std::max(1, job.steps);
    frames.reserve(static_cast<std::size_t>(((last - first) / step) + 1));
    for (int frame = first; frame <= last; frame += step) {
        frames.push_back(frame);
    }
    return frames;
}

// Frames on the -seq grid keep their sequence-relative output number, so re-rendering a subset
// overwrites the right files. Frames off the grid get unused numbers after the range instead of
// their list position, which could collide with a grid frame's output. Those numbers depend on the
// whole list, so a job with only a part of a list needs the complete one in -numberingIndices.
std::vector<int> buildOutputOffsets(const StitchJob &job, const std::vector<int> &frames)
{
    const int first = std::min(job.start, job.stop);
    const int last = std::max(job.start, job.stop);
    const int step = std::max(1, job.steps);
    auto isOnGrid = [first, last, step](int frameIndex) {
        return frameIndex >= first && frameIndex <= last && (frameIndex - first) % step == 0;
    };

    int nextFree = ((last - first) / step) + 1;
    std::unordered_map<int, int> offGridOffsets;
    for (const std::vector<int> *list : { &job.numberingIndices, &frames }) {
        for (const int frameIndex : *list) {
            if (!isOnGrid(frameIndex) && offGridOffsets.try_emplace(frameIndex, nextFree).second) {
                ++nextFree;
            }
        }
    }

    std::vector<int> offsets;
    offsets.reserve(frames.size());
    for (const int frameIndex : frames) {
        if (isOnGrid(frameIndex)) {
            offsets.push_back((frameIndex - first) / step);
            continue;
        }
        offsets.push_back(offGridOffsets.at(frameIndex));
        std::cerr << std::format("Warning: frame {} is outside -seq {} {} (step {}); writing it as output offset {}\n",
            frameIndex, first, last, step, offsets.back());
    }
    return offsets;
}

std::vector<int> parseFrameList(std::string text)
{
    std::ranges::replace(text, ';', ',');
    std::ranges::replace(text, '\n', ',');
    std::ranges::replace(text, '\t', ',');
    std::ranges::replace(text, ' ', ',');

    std::vector<int> frames;
    std::unordered_set<int> listed;
    auto add = [&frames, &listed](int frame) {
        if (listed.insert(frame).second) {
            frames.push_back(frame);
        }
    };

    std::stringstream stream(text);
    std::string token;
    while (frames.size() < MaxListedFrames && std::getline(stream, token, ',')) {
        if (token.empty()) {
            continue;
        }

        const std::size_t rangeSeparator = token.find("..");
        if (rangeSeparator != std::string::npos) {
            const int first = toInt(token.substr(0, rangeSeparator), std::numeric_limits<int>::min());
            const int last = toInt(token.substr(rangeSeparator + 2), std::numeric_limits<int>::min());
            if (first == std::numeric_limits<int>::min() || last == std::numeric_limits<int>::min()) {
                continue;
            }
            const std::int64_t direction = last >= first ? 1 : -1;
            for (std::int64_t frame = first; frame != last + direction && frames.size() < MaxListedFrames; frame += direction) {
                add(static_cast<int>(frame));
            }
            continue;
        }

        const int frame = toInt(token, std::numeric_limits<int>::min());
        if (frame != std::numeric_limits<int>::min()) {
            add(frame);
        }
    }
    return frames;
}

// A list that is too long for the command line comes in a file, as "@<path>"
std::string readListArgument(const std::string &argument)
{
    if (!argument.starts_with('@')) {
        return argument;
    }
    std::ifstream file(std::filesystem::path(argument.substr(1)));
    if (!file) {
        throw std::runtime_error(std::format("Could not read frame list {}", argument.substr(1)));
    }
    return { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
}

std::string joinFrameIndices(const std::vector<int> &frames)
{
    std::string text;
    for (std::size_t index = 0; index < frames.size();) {
        std::size_t end = index + 1;
        while (end < frames.size() && frames[end] == frames[end - 1] + 1) {
            ++end;
        }
        if (end - index < 3) {
            end = index + 1;
        }
        text += std::format("{}{}", text.empty() ? "" : ",", frames[index]);
        if (end - index > 1) {
            text += std::format("..{}", frames[end - 1]);
        }
        index = end;
    }
    return text;
}

std::string formatFileSize(std::uintmax_t bytes)
{
    constexpr std::uintmax_t KiB = 1024;
    constexpr std::uintmax_t MiB = KiB * 1024;
    if (bytes >= MiB) {
        return std::format("{:.1f} MiB", static_cast<double>(bytes) / static_cast<double>(MiB));
    }
    if (bytes >= KiB) {
        return std::format("{:.1f} KiB", static_cast<double>(bytes) / static_cast<double>(KiB));
    }
    return std::format("{} bytes", bytes);
}

bool isSmallerByPercent(std::uintmax_t bytes, std::uintmax_t referenceBytes, int percent)
{
    if (percent <= 0 || referenceBytes == 0 || bytes >= referenceBytes) {
        return false;
    }
    const double ratio = static_cast<double>(bytes) / static_cast<double>(referenceBytes);
    return ratio <= (1.0 - static_cast<double>(percent) / 100.0);
}

SequencePattern parseSequencePattern(const std::filesystem::path &path)
{
    SequencePattern pattern;
    pattern.directory = path.parent_path();
    pattern.suffix = path.extension().string();

    const std::string stem = path.stem().string();
    int digitCount = 0;
    for (auto it = stem.rbegin(); it != stem.rend(); ++it) {
        if (!std::isdigit(static_cast<unsigned char>(*it))) {
            break;
        }
        ++digitCount;
    }

    pattern.numbered = digitCount > 0;
    pattern.digitCount = digitCount;
    pattern.prefix = pattern.numbered ? stem.substr(0, stem.size() - static_cast<std::size_t>(digitCount)) : stem;
    pattern.leadingZero = pattern.numbered && stem[pattern.prefix.size()] == '0';
    return pattern;
}

std::filesystem::path framePathFor(const std::filesystem::path &path, int frameIndex)
{
    const SequencePattern pattern = parseSequencePattern(path);
    if (!pattern.numbered) {
        return path;
    }

    std::ostringstream filename;
    filename << pattern.prefix << std::setw(pattern.digitCount) << std::setfill('0') << frameIndex << pattern.suffix;
    const std::filesystem::path framePath = pattern.directory / filename.str();

    // Without a leading zero the number can also be from a sequence without padding (..., 9, 10, ...)
    const std::filesystem::path unpaddedPath = pattern.directory / std::format("{}{}{}", pattern.prefix, frameIndex, pattern.suffix);
    std::error_code error;
    if (!pattern.leadingZero && unpaddedPath != framePath
        && !std::filesystem::exists(CStitch::longPath(framePath), error) && std::filesystem::exists(CStitch::longPath(unpaddedPath), error)) {
        return unpaddedPath;
    }
    return framePath;
}

RgbaImage convertToRgba(const CStitch::Wuffs::Image &image)
{
    RgbaImage output;
    output.width = image.width;
    output.height = image.height;
    output.pixels.resize(static_cast<std::size_t>(output.width) * static_cast<std::size_t>(output.height) * 4u);

    const std::size_t bytesPerPixel = image.bytesPerPixel();
    for (int y = 0; y < output.height; ++y) {
        for (int x = 0; x < output.width; ++x) {
            const std::size_t src = (static_cast<std::size_t>(y) * static_cast<std::size_t>(output.width) + static_cast<std::size_t>(x)) * bytesPerPixel;
            const std::size_t dst = (static_cast<std::size_t>(y) * static_cast<std::size_t>(output.width) + static_cast<std::size_t>(x)) * 4u;
            switch (image.format) {
                case CStitch::Wuffs::Image::PixelDataFormat::Gray8:
                    output.pixels[dst + 0] = image.pixels[src];
                    output.pixels[dst + 1] = image.pixels[src];
                    output.pixels[dst + 2] = image.pixels[src];
                    output.pixels[dst + 3] = 255;
                    break;
                case CStitch::Wuffs::Image::PixelDataFormat::Rgb8:
                    output.pixels[dst + 0] = image.pixels[src + 0];
                    output.pixels[dst + 1] = image.pixels[src + 1];
                    output.pixels[dst + 2] = image.pixels[src + 2];
                    output.pixels[dst + 3] = 255;
                    break;
                case CStitch::Wuffs::Image::PixelDataFormat::Bgr8:
                    output.pixels[dst + 0] = image.pixels[src + 2];
                    output.pixels[dst + 1] = image.pixels[src + 1];
                    output.pixels[dst + 2] = image.pixels[src + 0];
                    output.pixels[dst + 3] = 255;
                    break;
                case CStitch::Wuffs::Image::PixelDataFormat::Rgba8:
                    output.pixels[dst + 0] = image.pixels[src + 0];
                    output.pixels[dst + 1] = image.pixels[src + 1];
                    output.pixels[dst + 2] = image.pixels[src + 2];
                    output.pixels[dst + 3] = image.pixels[src + 3];
                    break;
                case CStitch::Wuffs::Image::PixelDataFormat::Bgra8:
                    output.pixels[dst + 0] = image.pixels[src + 2];
                    output.pixels[dst + 1] = image.pixels[src + 1];
                    output.pixels[dst + 2] = image.pixels[src + 0];
                    output.pixels[dst + 3] = image.pixels[src + 3];
                    break;
            }
        }
    }
    return output;
}

bool loadImage(const std::filesystem::path &path, RgbaImage &image, CStitch::Wuffs::DecodeContext &context, std::string *error)
{
    CStitch::Wuffs::Image decoded;
    if (!CStitch::Wuffs::decodeFile(path, decoded, context, error)) {
        return false;
    }
    image = convertToRgba(decoded);
    return true;
}

bool loadImageWithAttempts(const std::filesystem::path &facePath, int frameIndex, RgbaImage &image, CStitch::Wuffs::DecodeContext &context, const StitchJob &job, std::string *error)
{
    std::string lastError;
    const int attempts = std::max(1, job.loadAttemptsMax);
    for (int attempt = 1; attempt <= attempts; ++attempt) {
        // Looked up every time, since the file may not have been there before
        const std::filesystem::path path = framePathFor(facePath, frameIndex);
        std::error_code beforeError;
        const std::uintmax_t beforeSize = std::filesystem::file_size(CStitch::longPath(path), beforeError);

        std::string decodeError;
        const bool decoded = loadImage(path, image, context, &decodeError);

        std::error_code afterError;
        const std::uintmax_t afterSize = std::filesystem::file_size(CStitch::longPath(path), afterError);
        const bool changedDuringRead = !beforeError && !afterError && beforeSize != afterSize;

        if (decoded && !changedDuringRead) {
            return true;
        }

        lastError = changedDuringRead
            ? std::format("Image file size changed while reading '{}': {} -> {}", path.string(), formatFileSize(beforeSize), formatFileSize(afterSize))
            : (decodeError.empty() ? std::format("Could not load {}", path.string()) : std::move(decodeError));

        if (attempt < attempts && job.loadAttemptsSleep > 0) {
            std::this_thread::sleep_for(std::chrono::seconds(job.loadAttemptsSleep));
        }
    }

    if (error) {
        *error = std::move(lastError);
    }
    return false;
}

sgct::Image toSgctImage(const RgbaImage &image)
{
    sgct::Image output;
    output.setSize(sgct::ivec2{ image.width, image.height });
    output.setChannels(4);
    output.setBytesPerChannel(1);
    output.allocateOrResizeData();

    unsigned char *target = output.data();
    for (int y = 0; y < image.height; ++y) {
        const int targetY = image.height - 1 - y;
        for (int x = 0; x < image.width; ++x) {
            const std::size_t sourceOffset = (static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) + static_cast<std::size_t>(x)) * 4u;
            const std::size_t targetOffset = (static_cast<std::size_t>(targetY) * static_cast<std::size_t>(image.width) + static_cast<std::size_t>(x)) * 4u;
            target[targetOffset + 0] = image.pixels[sourceOffset + 2];
            target[targetOffset + 1] = image.pixels[sourceOffset + 1];
            target[targetOffset + 2] = image.pixels[sourceOffset + 0];
            target[targetOffset + 3] = image.pixels[sourceOffset + 3];
        }
    }

    return output;
}

std::string faceName(std::size_t index)
{
    switch (index) {
        case 0: return "left";
        case 1: return "right";
        case 2: return "top";
        case 3: return "bottom";
        default: return "input";
    }
}

struct LoadedFrame {
    int frameIndex = 0;
    int frameOffset = 0;
    std::array<RgbaImage, 4> images;
    int remainingFaces = 4;
    bool failed = false;
    std::string error;
};

struct LoadTask {
    std::shared_ptr<LoadedFrame> frame;
    std::size_t faceIndex = 0;
};

class CubemapFrameLoader {
public:
    explicit CubemapFrameLoader(const StitchJob &job)
        : m_job(job)
        , m_frameIndices(buildFrameIndices(job))
        , m_totalFrames(static_cast<int>(m_frameIndices.size()))
        , m_threadCount(normalizeCubemapThreadCount(job.loadingThreads, 8))
        , m_maxBufferedFrames(std::max(1, m_threadCount / 4))
    {
        for (std::size_t index = 0; index < m_inputPaths.size(); ++index) {
            m_inputPaths[index] = job.textures[index];
        }
    }

    ~CubemapFrameLoader()
    {
        stop();
    }

    void start()
    {
        {
            std::lock_guard lock(m_mutex);
            scheduleMoreLocked();
        }
        for (int index = 0; index < m_threadCount; ++index) {
            m_workers.emplace_back(&CubemapFrameLoader::workerLoop, this);
        }
    }

    bool next(std::array<RgbaImage, 4> &images, int &frameIndex, int &frameOffset, bool &skipped, std::string &error)
    {
        std::unique_lock lock(m_mutex);
        m_ready.wait(lock, [this]() {
            return m_stopping || (!m_frames.empty() && m_frames.front()->remainingFaces == 0);
        });

        if (m_stopping || m_frames.empty()) {
            error = "Image loading stopped";
            return false;
        }

        std::shared_ptr<LoadedFrame> frame = m_frames.front();
        m_frames.pop_front();
        scheduleMoreLocked();
        lock.unlock();
        m_tasksAvailable.notify_all();

        frameIndex = frame->frameIndex;
        frameOffset = frame->frameOffset;
        if (frame->failed) {
            skipped = true;
            error = frame->error.empty() ? "Could not load cubemap frame" : frame->error;
            return true;
        }

        skipped = false;
        images = std::move(frame->images);
        return true;
    }

    void stop()
    {
        {
            std::lock_guard lock(m_mutex);
            m_stopping = true;
        }
        m_tasksAvailable.notify_all();
        m_ready.notify_all();
        for (std::thread &worker : m_workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        m_workers.clear();
    }

    int threadCount() const { return m_threadCount; }
    int maxBufferedFrames() const { return m_maxBufferedFrames; }

private:
    void scheduleMoreLocked()
    {
        while (!m_stopping && m_scheduledFrames < m_totalFrames && static_cast<int>(m_frames.size()) < m_maxBufferedFrames) {
            auto frame = std::make_shared<LoadedFrame>();
            frame->frameOffset = m_scheduledFrames;
            frame->frameIndex = m_frameIndices[static_cast<std::size_t>(m_scheduledFrames)];
            m_frames.push_back(frame);

            for (std::size_t faceIndex = 0; faceIndex < m_inputPaths.size(); ++faceIndex) {
                m_tasks.push_back({ frame, faceIndex });
            }
            ++m_scheduledFrames;
        }
    }

    void workerLoop()
    {
        CStitch::Wuffs::DecodeContext context;
        while (true) {
            LoadTask task;
            {
                std::unique_lock lock(m_mutex);
                m_tasksAvailable.wait(lock, [this]() {
                    return m_stopping || !m_tasks.empty();
                });
                if (m_stopping && m_tasks.empty()) {
                    return;
                }
                task = std::move(m_tasks.front());
                m_tasks.pop_front();
            }

            RgbaImage image;
            std::string error;
            bool ok = false;
            try {
                ok = loadImageWithAttempts(m_inputPaths[task.faceIndex], task.frame->frameIndex, image, context, m_job, &error);
            }
            catch (const std::exception &exception) {
                error = std::format("Could not load the {} face: {}", faceName(task.faceIndex), exception.what());
            }

            {
                std::lock_guard lock(m_mutex);
                if (ok) {
                    task.frame->images[task.faceIndex] = std::move(image);
                }
                else {
                    task.frame->failed = true;
                    if (task.frame->error.empty()) {
                        task.frame->error = error;
                    }
                }
                --task.frame->remainingFaces;
            }
            m_ready.notify_all();
        }
    }

    const StitchJob &m_job;
    std::array<std::filesystem::path, 4> m_inputPaths;
    std::vector<int> m_frameIndices;
    const int m_totalFrames = 0;
    const int m_threadCount = 4;
    const int m_maxBufferedFrames = 1;
    int m_scheduledFrames = 0;
    bool m_stopping = false;
    std::mutex m_mutex;
    std::condition_variable m_tasksAvailable;
    std::condition_variable m_ready;
    std::deque<LoadTask> m_tasks;
    std::deque<std::shared_ptr<LoadedFrame>> m_frames;
    std::vector<std::thread> m_workers;
};

struct SaveTask {
    int frameIndex = 0;
    std::filesystem::path path;
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgbaBottomUp;
};

// stb ignores write errors, such as a full disk, when it writes a file by itself. Writes to the buffer
// of the stream, since stb writes a JPEG byte by byte.
void writeToStream(void *context, void *data, int size)
{
    auto *stream = static_cast<std::ofstream *>(context);
    if (stream->rdbuf()->sputn(static_cast<const char *>(data), size) != size) {
        stream->setstate(std::ios::badbit);
    }
}

// Turns the compression setting (0 to 9) into the row filters that libpng may use
int pngFilters(int compression)
{
    if (compression <= 3) {
        return PNG_FILTER_UP;  // The fastest
    }
    return compression <= 6 ? PNG_FILTER_PAETH : PNG_ALL_FILTERS;  // The best filter for each row takes the longest
}

// The error is what went wrong in libpng. Write errors are left in the stream.
bool writePng(std::ofstream &file, const SaveTask &task, int compression, std::string &error)
{
    const auto onError = [](png_structp png, png_const_charp message) {
        *static_cast<std::string *>(png_get_error_ptr(png)) = message;
        png_longjmp(png, 1);
    };
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, &error, onError, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        error = "Not enough memory";
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {  // onError() ends up here
        png_destroy_write_struct(&png, &info);
        return false;
    }

    png_set_write_fn(png, &file, [](png_structp writer, png_bytep data, std::size_t size) {
        writeToStream(png_get_io_ptr(writer), data, static_cast<int>(size));
    }, [](png_structp) {});
    png_set_IHDR(png, info, static_cast<png_uint_32>(task.width), static_cast<png_uint_32>(task.height), 8,
        PNG_COLOR_TYPE_RGB_ALPHA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    // On filtered images, searching for longer matches than runs takes much more time and saves almost nothing
    png_set_compression_strategy(png, Z_RLE);
    png_set_compression_level(png, 1);
    png_set_compression_buffer_size(png, 1024 * 1024);
    png_set_filter(png, PNG_FILTER_TYPE_DEFAULT, pngFilters(compression));
    png_write_info(png, info);
    const std::size_t rowSize = static_cast<std::size_t>(task.width) * 4u;
    for (int y = task.height - 1; y >= 0; --y) {
        png_write_row(png, task.rgbaBottomUp.data() + static_cast<std::size_t>(y) * rowSize);
    }
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return true;
}

bool writeImage(SaveTask &task, const StitchJob &job, std::string &error)
{
    std::error_code fsError;
    const std::filesystem::path target = std::filesystem::absolute(task.path, fsError);
    if (fsError) {
        error = std::format("Could not resolve output path: {}", fsError.message());
        return false;
    }
    if (!target.parent_path().empty()) {
        std::filesystem::create_directories(CStitch::longPath(target.parent_path()), fsError);
        if (fsError) {
            error = std::format("Could not create output folder {}: {}", target.parent_path().string(), fsError.message());
            return false;
        }
    }
    // Write to a temporary file next to the target and rename it into place, so an abort or
    // crash never leaves a truncated image under the final name
    const std::filesystem::path temporary = CStitch::longPath(target.parent_path() / (target.filename() += ".partial"));

    std::vector<std::uint8_t> &rgba = task.rgbaBottomUp;
    if (!job.alpha) {
        // Translucent input must not make the output translucent unless alpha is preserved
        for (std::size_t offset = 3; offset < rgba.size(); offset += 4) {
            rgba[offset] = 255;
        }
    }

    std::ofstream file(temporary, std::ios::binary);
    bool written = false;
    std::string reason;
    if (job.format == "jpeg") {
        std::vector<std::uint8_t> rgb(rgba.size() / 4u * 3u);
        for (std::size_t from = 0, to = 0; from < rgba.size(); from += 4, to += 3) {
            rgb[to + 0] = rgba[from + 0];
            rgb[to + 1] = rgba[from + 1];
            rgb[to + 2] = rgba[from + 2];
        }
        written = stbi_write_jpg_to_func(writeToStream, &file, task.width, task.height, 3, rgb.data(), job.quality) != 0;
    }
    else if (job.format == "tga") {
        written = stbi_write_tga_to_func(writeToStream, &file, task.width, task.height, 4, rgba.data()) != 0;
    }
    else {
        written = writePng(file, task, job.compression, reason);
    }
    file.close();

    if (!written || !file) {
        std::filesystem::remove(temporary, fsError);
        error = std::format("Could not write {}{}{}", target.string(), reason.empty() ? "" : ": ", reason);
        return false;
    }

    // rename() replaces an existing target atomically on the same volume
    std::filesystem::rename(temporary, CStitch::longPath(target), fsError);
    if (fsError) {
        const std::string message = fsError.message();
        std::filesystem::remove(temporary, fsError);
        error = std::format("Could not move {} into place: {}", target.string(), message);
        return false;
    }
    return true;
}

class SaveQueue {
public:
    SaveQueue(const StitchJob &job, FrameReporter &reporter)
        : m_job(job)
        , m_reporter(reporter)
        , m_threadCount(std::clamp(job.encodingThreads, 1, 128))
    {}

    ~SaveQueue()
    {
        stop();
    }

    void start()
    {
        stbi_flip_vertically_on_write(1);  // OpenGL gives the lowest row first
        for (int index = 0; index < m_threadCount; ++index) {
            m_workers.emplace_back(&SaveQueue::workerLoop, this);
        }
    }

    void enqueue(SaveTask task)
    {
        {
            // Block the render thread when encoding falls behind, instead of buffering
            // full-resolution frames without limit
            std::unique_lock lock(m_mutex);
            m_spaceAvailable.wait(lock, [this]() {
                return m_stopping || m_tasks.size() < maxQueuedTasks();
            });
            m_tasks.push_back(std::move(task));
        }
        m_available.notify_one();
    }

    // Saves the frames that are still queued first
    void stop()
    {
        {
            std::lock_guard lock(m_mutex);
            m_stopping = true;
        }
        m_available.notify_all();
        m_spaceAvailable.notify_all();
        for (std::thread &worker : m_workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        m_workers.clear();
    }

    int threadCount() const { return m_threadCount; }

private:
    std::size_t maxQueuedTasks() const
    {
        return static_cast<std::size_t>(m_threadCount) * 2u;
    }

    void workerLoop()
    {
        while (true) {
            SaveTask task;
            {
                std::unique_lock lock(m_mutex);
                m_available.wait(lock, [this]() {
                    return m_stopping || !m_tasks.empty();
                });
                if (m_stopping && m_tasks.empty()) {
                    return;
                }
                task = std::move(m_tasks.front());
                m_tasks.pop_front();
            }
            m_spaceAvailable.notify_one();

            std::string error;
            bool ok = false;
            try {
                ok = writeImage(task, m_job, error);
            }
            catch (const std::exception &exception) {
                error = std::format("Could not save the frame: {}", exception.what());
            }
            if (ok) {
                m_reporter.saved(task.frameIndex);
            }
            else {
                m_reporter.failed(task.frameIndex, error);
            }
        }
    }

    const StitchJob &m_job;
    FrameReporter &m_reporter;
    const int m_threadCount = 1;
    std::mutex m_mutex;
    std::condition_variable m_available;
    std::condition_variable m_spaceAvailable;
    std::deque<SaveTask> m_tasks;
    std::vector<std::thread> m_workers;
    bool m_stopping = false;
};

enum class GpuSide {
    Right = 0,
    Bottom,
    Top,
    Left
};

enum class GpuRotation {
    Deg0,
    Deg90,
    Deg180,
    Deg270
};

struct GpuVertex {
    float x = 0.0f;
    float y = 0.0f;
    float s = 0.0f;
    float t = 0.0f;
};

struct GpuGeometry {
    GLuint vao = 0;
    GLuint vbo = 0;
    std::array<GLuint, 4> ibos = { 0, 0, 0, 0 };
};

struct GpuFxaaPass {
    GLuint texture = 0;
    GLuint framebuffer = 0;
    GLuint vao = 0;  // Empty: the shader makes up the vertices, but core OpenGL still needs one bound
};

struct GpuStitchState {
    const StitchJob *job = nullptr;
    std::array<std::filesystem::path, 4> inputPaths;
    std::array<GLuint, 4> textureIds = { 0, 0, 0, 0 };
    std::array<GpuRotation, 4> rotations = {
        GpuRotation::Deg0,
        GpuRotation::Deg0,
        GpuRotation::Deg0,
        GpuRotation::Deg0
    };
    GpuGeometry geometry;
    GpuFxaaPass fxaa;
    GLint textureUniform = -1;
    std::vector<std::filesystem::path> finalOutputs;
    std::unique_ptr<FrameReporter> reporter;
    std::unique_ptr<CubemapFrameLoader> loader;
    std::unique_ptr<SaveQueue> saveQueue;
    std::vector<int> frameIndices;
    int fetchedFrames = 0;  // Frames taken from the loader
    int totalFrames = 0;
    int drawCounter = 0;
    int readbackFrameOffset = -1;
    bool shouldReadback = false;
    bool readbackFailed = false;
    std::string readbackError;
    bool terminateAfterDraw = false;
};

GpuStitchState *g_gpuState = nullptr;

constexpr std::string_view GpuVertexShader = R"(
#version 330 core

layout(location = 0) in vec2 in_position;
layout(location = 1) in vec2 in_texCoords;

out vec2 texCoords;

void main() {
    gl_Position = vec4(in_position, 0.0, 1.0);
    texCoords = in_texCoords;
}
)";

constexpr std::string_view GpuFragmentShader = R"(
#version 330 core

in vec2 texCoords;

out vec4 color;

uniform sampler2D tex;

void main() {
    color = texture(tex, texCoords);
}
)";

// One triangle that covers the whole target
constexpr std::string_view FullScreenVertexShader = R"(
#version 330 core

out vec2 texCoords;

void main() {
    texCoords = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(texCoords * 2.0 - 1.0, 0.0, 1.0);
}
)";

// FXAA by Timothy Lottes (NVIDIA): finds edges from the brightness of the diagonal neighbours and
// blurs along them. Uses the same thresholds as SGCT's FXAA
constexpr std::string_view FxaaFragmentShader = R"(
#version 330 core

in vec2 texCoords;

out vec4 color;

uniform sampler2D tex;

const float EdgeThreshold = 1.0 / 8.0;      // Contrast of an edge, relative to the brightest neighbour
const float EdgeThresholdMin = 1.0 / 16.0;  // Contrast of an edge in dark areas
const float SpanMax = 8.0;                  // Longest blur in pixels

float luma(vec4 value) {
    return dot(value.rgb, vec3(0.299, 0.587, 0.114));
}

void main() {
    vec2 pixel = 1.0 / vec2(textureSize(tex, 0));
    vec4 center = texelFetch(tex, ivec2(gl_FragCoord.xy), 0);
    float lumaM = luma(center);
    float lumaNW = luma(texture(tex, texCoords + vec2(-0.5, -0.5) * pixel));
    float lumaNE = luma(texture(tex, texCoords + vec2( 0.5, -0.5) * pixel));
    float lumaSW = luma(texture(tex, texCoords + vec2(-0.5,  0.5) * pixel));
    float lumaSE = luma(texture(tex, texCoords + vec2( 0.5,  0.5) * pixel));

    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));
    if (lumaMax - lumaMin < max(EdgeThresholdMin, lumaMax * EdgeThreshold)) {
        color = center;
        return;
    }

    vec2 direction = vec2((lumaSW + lumaSE) - (lumaNW + lumaNE), (lumaNW + lumaSW) - (lumaNE + lumaSE));
    float reduce = max((lumaNW + lumaNE + lumaSW + lumaSE) / 16.0, 1.0 / 128.0);
    direction /= min(abs(direction.x), abs(direction.y)) + reduce;
    direction = clamp(direction, -SpanMax, SpanMax) * pixel;

    vec4 inner = 0.5 * (texture(tex, texCoords - direction / 6.0) + texture(tex, texCoords + direction / 6.0));
    vec4 outer = 0.5 * inner + 0.25 * (texture(tex, texCoords - direction / 2.0) + texture(tex, texCoords + direction / 2.0));
    float lumaOuter = luma(outer);
    color = (lumaOuter < lumaMin || lumaOuter > lumaMax) ? inner : outer;
}
)";

GpuRotation gpuRotationFromDegrees(int value)
{
    const int normalized = ((value % 360) + 360) % 360;
    switch (normalized) {
        case 90: return GpuRotation::Deg90;
        case 180: return GpuRotation::Deg180;
        case 270: return GpuRotation::Deg270;
        default: return GpuRotation::Deg0;
    }
}

std::size_t gpuSideIndexForInput(std::size_t inputIndex)
{
    switch (inputIndex) {
        case 0: return static_cast<std::size_t>(GpuSide::Left);
        case 1: return static_cast<std::size_t>(GpuSide::Right);
        case 2: return static_cast<std::size_t>(GpuSide::Top);
        case 3: return static_cast<std::size_t>(GpuSide::Bottom);
        default: return 0;
    }
}

GpuRotation gpuRotationForSide(const GpuStitchState &state, GpuSide side)
{
    switch (side) {
        case GpuSide::Left: return state.rotations[0];
        case GpuSide::Right: return state.rotations[1];
        case GpuSide::Top: return state.rotations[2];
        case GpuSide::Bottom: return state.rotations[3];
    }
    return GpuRotation::Deg0;
}

bool uploadGpuFrame(GpuStitchState &state, const std::array<RgbaImage, 4> &images)
{
    for (GLuint &textureId : state.textureIds) {
        if (textureId != 0) {
            sgct::TextureManager::instance().removeTexture(textureId);
            textureId = 0;
        }
    }

    for (std::size_t inputIndex = 0; inputIndex < images.size(); ++inputIndex) {
        sgct::Image sgctImage = toSgctImage(images[inputIndex]);
        state.textureIds[gpuSideIndexForInput(inputIndex)] = sgct::TextureManager::instance().loadTexture(
            sgctImage,
            true,
            1.0f,
            1
        );
    }

    return true;
}

void gpuDrawFace(const GpuStitchState &state, GpuRotation rotation)
{
    glBindVertexArray(state.geometry.vao);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, state.geometry.ibos[static_cast<std::size_t>(rotation)]);
    sgct::ShaderManager::instance().shaderProgram("cstitch_face").bind();
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, nullptr);
    sgct::ShaderProgram::unbind();
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glBindVertexArray(0);
}

void initFxaaPass(GpuFxaaPass &pass, int resolution)
{
    glCreateTextures(GL_TEXTURE_2D, 1, &pass.texture);
    glTextureStorage2D(pass.texture, 1, GL_RGBA8, resolution, resolution);
    glCreateFramebuffers(1, &pass.framebuffer);
    glNamedFramebufferTexture(pass.framebuffer, GL_COLOR_ATTACHMENT0, pass.texture, 0);
    if (glCheckNamedFramebufferStatus(pass.framebuffer, GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        throw std::runtime_error("Could not create the FXAA render target");
    }
    glGenVertexArrays(1, &pass.vao);
    sgct::ShaderManager::instance().addShaderProgram("cstitch_fxaa", FullScreenVertexShader, FxaaFragmentShader);
}

// Returns the texture that holds the anti-aliased copy of the frame
GLuint runFxaaPass(const GpuFxaaPass &pass, GLuint frameTexture, const sgct::ivec2 &resolution)
{
    glBindFramebuffer(GL_FRAMEBUFFER, pass.framebuffer);
    glViewport(0, 0, resolution.x, resolution.y);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glBindTextureUnit(0, frameTexture);
    sgct::ShaderManager::instance().shaderProgram("cstitch_fxaa").bind();
    glBindVertexArray(pass.vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    sgct::ShaderProgram::unbind();
    glBindTextureUnit(0, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return pass.texture;
}

void gpuPreWindow()
{
    if (!g_gpuState || !g_gpuState->job) {
        return;
    }

    const StitchJob &job = *g_gpuState->job;
    sgct::Engine::defaultUser().setEyeSeparation(static_cast<float>(activeEyeSeparation(job)));

    const float fisheyeOffset = static_cast<float>(offAxisFisheyeOffset(job));

    for (const std::unique_ptr<sgct::Window> &window : sgct::Engine::instance().windows()) {
        for (const std::unique_ptr<sgct::Viewport> &viewport : window->viewports()) {
            sgct::NonLinearProjection *projection = viewport->nonLinearProjection();
            if (!projection) {
                continue;
            }
            projection->setCubemapResolution(job.cubemapResolution);
            projection->setInterpolationMode(
                job.cubic ?
                    sgct::NonLinearProjection::InterpolationMode::Cubic :
                    sgct::NonLinearProjection::InterpolationMode::Linear
            );

            if (sgct::FisheyeProjection *fisheye = dynamic_cast<sgct::FisheyeProjection *>(projection)) {
                fisheye->setDomeDiameter(static_cast<float>(job.domeDiameter));
                fisheye->setFOV(static_cast<float>(job.fisheyeFov));
                fisheye->setOffset(sgct::vec3{ fisheyeOffset, 0.0f, 0.0f });
            }
        }
    }
}

void gpuInitOpenGL(GLFWwindow *)
{
    if (!g_gpuState) {
        return;
    }

    GpuGeometry &geometry = g_gpuState->geometry;
    glEnable(GL_DEPTH_TEST);

    glGenVertexArrays(1, &geometry.vao);
    glGenBuffers(1, &geometry.vbo);
    glGenBuffers(static_cast<GLsizei>(geometry.ibos.size()), geometry.ibos.data());

    const std::vector<GpuVertex> vertices = {
        { -1.0f, -1.0f, 0.0f, 0.0f }, { -1.0f,  1.0f, 0.0f, 1.0f }, {  1.0f,  1.0f, 1.0f, 1.0f }, {  1.0f, -1.0f, 1.0f, 0.0f },
        { -1.0f, -1.0f, 1.0f, 0.0f }, { -1.0f,  1.0f, 0.0f, 0.0f }, {  1.0f,  1.0f, 0.0f, 1.0f }, {  1.0f, -1.0f, 1.0f, 1.0f },
        { -1.0f, -1.0f, 1.0f, 1.0f }, { -1.0f,  1.0f, 1.0f, 0.0f }, {  1.0f,  1.0f, 0.0f, 0.0f }, {  1.0f, -1.0f, 0.0f, 1.0f },
        { -1.0f, -1.0f, 0.0f, 1.0f }, { -1.0f,  1.0f, 1.0f, 1.0f }, {  1.0f,  1.0f, 1.0f, 0.0f }, {  1.0f, -1.0f, 0.0f, 0.0f }
    };

    glBindVertexArray(geometry.vao);
    glBindBuffer(GL_ARRAY_BUFFER, geometry.vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertices.size() * sizeof(GpuVertex)), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), reinterpret_cast<const void *>(2 * sizeof(float)));

    const std::array<std::array<std::uint8_t, 6>, 4> indices = {{
        {{ 0, 2, 1, 0, 3, 2 }},
        {{ 4, 6, 5, 4, 7, 6 }},
        {{ 8, 10, 9, 8, 11, 10 }},
        {{ 12, 14, 13, 12, 15, 14 }}
    }};
    for (std::size_t index = 0; index < indices.size(); ++index) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, geometry.ibos[index]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(indices[index].size() * sizeof(std::uint8_t)), indices[index].data(), GL_STATIC_DRAW);
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glBindVertexArray(0);

    sgct::ShaderManager::instance().addShaderProgram("cstitch_face", GpuVertexShader, GpuFragmentShader);
    g_gpuState->textureUniform = glGetUniformLocation(
        sgct::ShaderManager::instance().shaderProgram("cstitch_face").id(),
        "tex"
    );

    if (g_gpuState->job->fxaa) {
        initFxaaPass(g_gpuState->fxaa, g_gpuState->job->resolution);
    }
}

void gpuPreSync()
{
    if (!g_gpuState) {
        return;
    }

    GpuStitchState &state = *g_gpuState;
    if (state.fetchedFrames < state.totalFrames) {
        std::array<RgbaImage, 4> images;
        int frameIndex = 0;
        int frameOffset = 0;
        bool skipped = false;
        std::string error;
        if (!state.loader || !state.loader->next(images, frameIndex, frameOffset, skipped, error)) {
            state.readbackFailed = true;
            state.readbackError = error.empty() ? "Could not load cubemap frame" : error;
            sgct::Engine::instance().terminate();
            return;
        }
        ++state.fetchedFrames;
        if (skipped) {
            state.reporter->failed(frameIndex, error);
            if (state.fetchedFrames >= state.totalFrames) {
                state.terminateAfterDraw = true;
            }
            return;
        }
        if (!uploadGpuFrame(state, images)) {
            state.readbackFailed = true;
            state.readbackError = "Could not upload cubemap textures";
            sgct::Engine::instance().terminate();
            return;
        }

        state.shouldReadback = true;
        state.readbackFrameOffset = frameOffset;
        state.drawCounter = 0;
    }
    else {
        state.terminateAfterDraw = true;
    }
}

void gpuPostSyncPreDraw()
{
}

void gpuDraw(const sgct::RenderData &)
{
    if (!g_gpuState) {
        return;
    }

    GpuStitchState &state = *g_gpuState;
    const std::size_t index = static_cast<std::size_t>(state.drawCounter++ % 4);
    const GLuint textureId = state.textureIds[index];
    if (textureId == 0) {
        return;
    }

    // The faces are copied as they are: blending would darken translucent input
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureId);
    glBindTextureUnit(0, textureId);
    const sgct::ShaderProgram &shader = sgct::ShaderManager::instance().shaderProgram("cstitch_face");
    if (state.textureUniform >= 0) {
        glProgramUniform1i(shader.id(), state.textureUniform, 0);
    }

    const GpuSide side = static_cast<GpuSide>(index);
    gpuDrawFace(state, gpuRotationForSide(state, side));
}

void gpuPostDraw()
{
    if (!g_gpuState) {
        return;
    }

    GpuStitchState &state = *g_gpuState;
    if (state.shouldReadback && state.readbackFrameOffset >= 0) {
        state.shouldReadback = false;
        try {
            const auto &windows = sgct::Engine::instance().windows();
            if (windows.empty()) {
                throw std::runtime_error("No SGCT window available for readback");
            }

            const std::filesystem::path framePath = state.finalOutputs.at(static_cast<std::size_t>(state.readbackFrameOffset));
            for (const std::unique_ptr<sgct::Window> &windowPointer : windows) {
                const sgct::Window &window = *windowPointer;
                const sgct::ivec2 resolution = window.framebufferResolution();
                SaveTask task;
                task.frameIndex = state.frameIndices.at(static_cast<std::size_t>(state.readbackFrameOffset));
                task.path = outputPathForWindow(framePath, window.id(), windows.size());
                task.width = resolution.x;
                task.height = resolution.y;
                task.rgbaBottomUp.resize(static_cast<std::size_t>(resolution.x) * static_cast<std::size_t>(resolution.y) * 4u);

                GLuint textureId = window.frameBufferTextureEye(sgct::Eye::MonoOrLeft);
                if (state.job->fxaa) {
                    textureId = runFxaaPass(state.fxaa, textureId, resolution);
                }
                glBindTexture(GL_TEXTURE_2D, textureId);
                glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, task.rgbaBottomUp.data());
                glBindTexture(GL_TEXTURE_2D, 0);

                state.saveQueue->enqueue(std::move(task));
            }
        }
        catch (const std::exception &exception) {
            state.readbackFailed = true;
            state.readbackError = exception.what();
            sgct::Engine::instance().terminate();
            return;
        }
    }

    if (state.terminateAfterDraw) {
        sgct::Engine::instance().terminate();
    }
}

void gpuCleanup()
{
    if (!g_gpuState) {
        return;
    }

    for (GLuint textureId : g_gpuState->textureIds) {
        if (textureId != 0) {
            sgct::TextureManager::instance().removeTexture(textureId);
        }
    }

    GpuGeometry &geometry = g_gpuState->geometry;
    if (geometry.vao != 0) {
        glDeleteVertexArrays(1, &geometry.vao);
    }
    if (geometry.vbo != 0) {
        glDeleteBuffers(1, &geometry.vbo);
    }
    glDeleteBuffers(static_cast<GLsizei>(geometry.ibos.size()), geometry.ibos.data());

    // Zero names are ignored, so this is fine without FXAA too
    GpuFxaaPass &fxaa = g_gpuState->fxaa;
    glDeleteVertexArrays(1, &fxaa.vao);
    glDeleteFramebuffers(1, &fxaa.framebuffer);
    glDeleteTextures(1, &fxaa.texture);
}

sgct::config::Cluster createGpuCluster(const StitchJob &job)
{
    sgct::config::FisheyeProjection fisheye;
    fisheye.fov = static_cast<float>(job.fisheyeFov);
    fisheye.quality = job.cubemapResolution;
    fisheye.interpolation = job.cubic ? sgct::config::FisheyeProjection::Interpolation::Cubic : sgct::config::FisheyeProjection::Interpolation::Linear;
    fisheye.diameter = static_cast<float>(job.domeDiameter);
    fisheye.background = sgct::vec4{ 0.0f, 0.0f, 0.0f, job.alpha ? 0.0f : 1.0f };

    sgct::config::Viewport viewport;
    viewport.position = sgct::vec2{ 0.0f, 0.0f };
    viewport.size = sgct::vec2{ 1.0f, 1.0f };
    viewport.projection = fisheye;

    sgct::config::Window window;
    window.id = 0;
    window.name = "stitch";
    window.size = sgct::ivec2{ 512, 512 };
    window.resolution = sgct::ivec2{ job.resolution, job.resolution };
    window.isFullScreen = false;
    window.alpha = job.alpha;
    // SGCT draws nothing into a multisampled window, and its FXAA shader does not link. MSAA would
    // not change the picture anyway (there is no geometry edge in it), and FXAA is done in runFxaaPass()
    window.msaa = 1;
    window.useFxaa = false;
    window.alwaysRender = true;
    window.takeScreenshot = true;
    window.stereo = sgct::config::Window::StereoMode::NoStereo;
    window.viewports.push_back(std::move(viewport));

    sgct::config::Node node;
    node.address = "localhost";
    node.port = 20401;
    node.windows.push_back(std::move(window));

    sgct::config::User user;
    user.eyeSeparation = static_cast<float>(activeEyeSeparation(job));
    user.position = sgct::vec3{ 0.0f, 0.0f, 0.0f };

    sgct::config::Cluster cluster;
    cluster.success = true;
    cluster.masterAddress = "localhost";
    cluster.nodes.push_back(std::move(node));
    cluster.users.push_back(std::move(user));
    return cluster;
}

bool runSgctOpenGlStitchJob(const StitchJob &job, bool &framesSkipped)
{
    framesSkipped = false;
    if (job.textures.size() < 4) {
        return false;
    }

    GpuStitchState state;
    state.job = &job;
    state.frameIndices = buildFrameIndices(job);
    state.totalFrames = static_cast<int>(state.frameIndices.size());
    state.reporter = std::make_unique<FrameReporter>(state.totalFrames);
    state.loader = std::make_unique<CubemapFrameLoader>(job);
    state.saveQueue = std::make_unique<SaveQueue>(job, *state.reporter);

    for (std::size_t index = 0; index < state.inputPaths.size(); ++index) {
        state.inputPaths[index] = job.textures[index];
    }
    for (std::size_t index = 0; index < state.rotations.size(); ++index) {
        state.rotations[index] = gpuRotationFromDegrees(job.rotations[index]);
    }
    // A custom frame list renders a subset of the -seq range (or of a longer list), so number it like
    // the whole
    const int numberingCount = job.frameIndices.empty()
        ? state.totalFrames
        : std::max({ state.totalFrames, static_cast<int>(job.numberingIndices.size()),
              (std::abs(job.stop - job.start) / std::max(1, job.steps)) + 1 });
    const std::vector<int> outputOffsets = buildOutputOffsets(job, state.frameIndices);
    for (const int outputOffset : outputOffsets) {
        state.finalOutputs.push_back(outputFramePath(job.leftOutput, job, job.outputStart + outputOffset, numberingCount));
    }

    sgct::Configuration configuration;
    configuration.isServer = true;
    configuration.nodeId = 0;
    configuration.ignoreSync = true;
    configuration.firmSync = false;
    configuration.nCaptureThreads = 1;
    configuration.addNodeNameInScreenshot = false;
    configuration.omitWindowNameInScreenshot = true;

    sgct::Engine::Callbacks callbacks;
    callbacks.preWindow = gpuPreWindow;
    callbacks.initOpenGL = gpuInitOpenGL;
    callbacks.preSync = gpuPreSync;
    callbacks.postSyncPreDraw = gpuPostSyncPreDraw;
    callbacks.draw = gpuDraw;
    callbacks.postDraw = gpuPostDraw;
    callbacks.cleanup = gpuCleanup;

    g_gpuState = &state;
    bool rendered = false;
    try {
        std::cout << std::format("Image loader using {} face worker thread(s) per eye, buffering {} cubemap frame(s)\n",
            state.loader->threadCount(), state.loader->maxBufferedFrames()) << std::flush;
        std::cout << std::format("Output saver using {} worker thread(s) per eye\n", state.saveQueue->threadCount()) << std::flush;
        state.loader->start();
        state.saveQueue->start();
        sgct::Engine::create(createGpuCluster(job), callbacks, configuration);
        sgct::Engine::instance().exec();
        rendered = state.fetchedFrames == state.totalFrames;
        sgct::Engine::destroy();
    }
    catch (const std::exception &exception) {
        std::cerr << "SGCT OpenGL stitch failed: " << exception.what() << "\n";
        sgct::Engine::destroy();
        g_gpuState = nullptr;
        return false;
    }
    g_gpuState = nullptr;

    state.loader->stop();
    state.saveQueue->stop();
    if (state.readbackFailed) {
        std::cerr << (state.readbackError.empty() ? std::string("Readback failed") : state.readbackError) << "\n";
    }
    if (!state.reporter->failedFrames().empty()) {
        std::cout << "Failed indices: " << joinFrameIndices(state.reporter->failedFrames()) << "\n" << std::flush;
        framesSkipped = true;
    }
    return rendered && !state.readbackFailed;
}

StitchJob parseArguments(const std::vector<std::string> &arguments)
{
    StitchJob job;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string &argument = arguments[index];
        if ((argument == "-tex" || argument == "--texture") && hasValue(arguments, index)) {
            job.textures.emplace_back(arguments[++index]);
        }
        else if (argument == "-leftPath" && hasValue(arguments, index)) {
            job.leftOutput = arguments[++index];
        }
        else if (argument == "-rightPath" && hasValue(arguments, index)) {
            job.rightOutput = arguments[++index];
        }
        else if (argument == "-start" && hasValue(arguments, index)) {
            job.outputStart = toInt(arguments[++index], job.outputStart);
        }
        else if (argument == "-steps" && hasValue(arguments, index)) {
            job.steps = std::max(1, toInt(arguments[++index], job.steps));
        }
        else if (argument == "-seq" && index + 2 < arguments.size()) {
            job.start = toInt(arguments[++index], job.start);
            job.stop = toInt(arguments[++index], job.stop);
        }
        else if ((argument == "-indices" || argument == "-frameList" || argument == "--indices") && hasValue(arguments, index)) {
            job.frameIndices = parseFrameList(readListArgument(arguments[++index]));
        }
        else if (argument == "-numberingIndices" && hasValue(arguments, index)) {
            job.numberingIndices = parseFrameList(readListArgument(arguments[++index]));
        }
        else if (argument == "-loadTextureAttemptsMax" && hasValue(arguments, index)) {
            job.loadAttemptsMax = std::max(1, toInt(arguments[++index], job.loadAttemptsMax));
        }
        else if (argument == "-loadTextureAttemptsSleep" && hasValue(arguments, index)) {
            job.loadAttemptsSleep = std::max(0, toInt(arguments[++index], job.loadAttemptsSleep));
        }
        else if (argument == "-rot" && index + 4 < arguments.size()) {
            job.rotations[0] = toInt(arguments[++index], 0);
            job.rotations[1] = toInt(arguments[++index], 0);
            job.rotations[2] = toInt(arguments[++index], 0);
            job.rotations[3] = toInt(arguments[++index], 0);
        }
        else if (argument == "-alpha" && hasValue(arguments, index)) {
            job.alpha = toInt(arguments[++index], 0) != 0;
        }
        else if (argument == "-stereo" && hasValue(arguments, index)) {
            job.stereo = toInt(arguments[++index], 0) != 0;
        }
        else if (argument == "-eye" && hasValue(arguments, index)) {
            const std::string value = arguments[++index];
            if (value == "left") {
                job.eyeMode = EyeMode::Left;
            }
            else if (value == "right") {
                job.eyeMode = EyeMode::Right;
            }
            else {
                job.eyeMode = EyeMode::Mono;
            }
        }
        else if (argument == "-fxaa" && hasValue(arguments, index)) {
            job.fxaa = toInt(arguments[++index], 0) != 0;
        }
        else if (argument == "-cubic" && hasValue(arguments, index)) {
            job.cubic = toInt(arguments[++index], 1) != 0;
        }
        else if ((argument == "-fisheyeFov" || argument == "-fov") && hasValue(arguments, index)) {
            job.fisheyeFov = std::clamp(toDouble(arguments[++index], job.fisheyeFov), 1.0, 360.0);
        }
        else if (argument == "-eyeSep" && hasValue(arguments, index)) {
            job.eyeSeparation = std::max(0.0, toDouble(arguments[++index], job.eyeSeparation));
        }
        else if (argument == "-diameter" && hasValue(arguments, index)) {
            job.domeDiameter = std::max(0.001, toDouble(arguments[++index], job.domeDiameter));
        }
        else if (argument == "-res" && hasValue(arguments, index)) {
            job.resolution = std::clamp(toInt(arguments[++index], job.resolution), 64, 32768);
        }
        else if (argument == "-cubemap" && hasValue(arguments, index)) {
            job.cubemapResolution = std::clamp(toInt(arguments[++index], job.cubemapResolution), 64, 32768);
        }
        else if (argument == "-format" && hasValue(arguments, index)) {
            job.format = normalizedFormat(arguments[++index]);
        }
        else if (argument == "-compression" && hasValue(arguments, index)) {
            job.compression = std::clamp(toInt(arguments[++index], job.compression), 0, 9);
        }
        else if (argument == "-quality" && hasValue(arguments, index)) {
            job.quality = std::clamp(toInt(arguments[++index], job.quality), 1, 100);
        }
        else if ((argument == "-loadingThreads" || argument == "-image-buffering-threads") && hasValue(arguments, index)) {
            job.loadingThreads = normalizeCubemapThreadCount(toInt(arguments[++index], job.loadingThreads), job.loadingThreads);
        }
        else if ((argument == "-encodingThreads" || argument == "-max-encoder-load-threads" || argument == "-captureThreads") && hasValue(arguments, index)) {
            job.encodingThreads = std::clamp(toInt(arguments[++index], job.encodingThreads), 1, 128);
        }
        else if (argument == "-verifyOnly" || argument == "--verify-only") {
            job.verifyOnly = true;
        }
    }
    return job;
}

void reportCriticalError(const std::string &message, const std::filesystem::path &path = {})
{
    std::string fullMessage = message;
    if (!path.empty()) {
        fullMessage += std::format(" ({})", path.string());
    }
    std::cout << "CriticalError " << fullMessage << "\n" << std::flush;
    std::cerr << fullMessage << "\n";
}

bool validateTextures(const StitchJob &job, int frameIndex, std::array<FileSizeObservation, 4> &fileSizes)
{
    const std::size_t expectedTextureCount = job.stereo ? 8u : 4u;
    if (job.textures.size() < expectedTextureCount) {
        std::cerr << "Expected " << expectedTextureCount << " cubemap face texture(s), got " << job.textures.size() << ".\n";
        return false;
    }

    bool ok = true;
    CStitch::Wuffs::DecodeContext context;
    for (std::size_t index = 0; index < expectedTextureCount; ++index) {
        const std::filesystem::path texture = framePathFor(job.textures[index], frameIndex);
        std::error_code fileSizeError;
        const std::uintmax_t fileSize = std::filesystem::file_size(CStitch::longPath(texture), fileSizeError);
        if (!fileSizeError && index < fileSizes.size()) {
            fileSizes[index] = { fileSize, true };
        }

        if (!std::filesystem::exists(CStitch::longPath(texture))) {
            reportCriticalError(std::format("Failed to verify {} input: Missing texture", faceName(index)), texture);
            ok = false;
            continue;
        }

        CStitch::Wuffs::ImageInfo info;
        std::string error;
        if (!CStitch::Wuffs::readImageInfo(texture, info, context, &error)) {
            reportCriticalError(std::format("Failed to verify {} input: {}", faceName(index), error.empty() ? std::string("Could not read image information") : error), texture);
            ok = false;
            continue;
        }
        std::cout << "Verified " << texture.string() << " " << info.width << "x" << info.height << "\n";
    }
    return ok;
}

bool validateTextureSequences(const StitchJob &job)
{
    bool ok = true;
    const std::vector<int> frames = buildFrameIndices(job);
    std::vector<std::array<FileSizeObservation, 4>> fileSizes(frames.size());
    for (std::size_t index = 0; index < frames.size(); ++index) {
        ok = validateTextures(job, frames[index], fileSizes[index]) && ok;
    }

    constexpr int ImageSizeWarningPercent = 25;
    for (std::size_t frameOffset = 0; frameOffset < frames.size(); ++frameOffset) {
        for (std::size_t faceIndex = 0; faceIndex < fileSizes[frameOffset].size(); ++faceIndex) {
            const FileSizeObservation &current = fileSizes[frameOffset][faceIndex];
            if (!current.known) {
                continue;
            }

            std::uintmax_t referenceBytes = 0;
            if (frameOffset > 0 && fileSizes[frameOffset - 1][faceIndex].known && isSmallerByPercent(current.bytes, fileSizes[frameOffset - 1][faceIndex].bytes, ImageSizeWarningPercent)) {
                referenceBytes = std::max(referenceBytes, fileSizes[frameOffset - 1][faceIndex].bytes);
            }
            if (frameOffset + 1 < frames.size() && fileSizes[frameOffset + 1][faceIndex].known && isSmallerByPercent(current.bytes, fileSizes[frameOffset + 1][faceIndex].bytes, ImageSizeWarningPercent)) {
                referenceBytes = std::max(referenceBytes, fileSizes[frameOffset + 1][faceIndex].bytes);
            }

            if (referenceBytes > 0) {
                const std::filesystem::path texture = framePathFor(job.textures[faceIndex], frames[frameOffset]);
                std::cout << std::format("VerificationWarning {} input: Image file is at least {}% smaller than a neighboring file ({} vs {}) ({})\n",
                    faceName(faceIndex),
                    ImageSizeWarningPercent,
                    formatFileSize(current.bytes),
                    formatFileSize(referenceBytes),
                    texture.string()) << std::flush;
            }
        }
    }
    return ok;
}

int runStitchJob(StitchJob job)
{
    std::cout << "C-Stitch node mode\n";
    std::cout << "Fisheye FOV: " << job.fisheyeFov << " deg, dome diameter: " << job.domeDiameter << " m, eye separation: " << job.eyeSeparation << " m\n";
    std::cout << "Eye mode: " << eyeModeName(job.eyeMode)
              << ", active eye separation: " << activeEyeSeparation(job) << " m"
              << ", off-axis fisheye offset: " << offAxisFisheyeOffset(job) << "\n";
    if (job.frameIndices.empty()) {
        std::cout << "Frames: " << job.start << " -> " << job.stop << " step " << job.steps << ", output start " << job.outputStart << "\n";
    }
    else {
        std::cout << "Frames: " << joinFrameIndices(job.frameIndices) << ", output start " << job.outputStart << "\n";
    }
    std::cout << "Output: " << job.leftOutput.string();
    if (job.stereo) {
        std::cout << " / " << job.rightOutput.string();
    }
    std::cout << ", format " << job.format << ", resolution " << job.resolution
              << ", loading threads/eye " << job.loadingThreads
              << ", encoding threads/eye " << job.encodingThreads << "\n";

    if (job.leftOutput.empty()) {
        std::cerr << "Left output path is required.\n";
        return EXIT_FAILURE;
    }
    if (job.stereo) {
        std::cerr << "Combined stereo node jobs are not supported. Launch separate --node jobs with -eye left and -eye right.\n";
        return EXIT_FAILURE;
    }
    if (job.fisheyeFov > MaxFourFaceFisheyeFov) {
        // Four input faces only cover a hemisphere. Above 180 degrees SGCT switches to a five/six-face
        // cube with a different orientation, which the four-face input cannot feed
        std::cerr << std::format("Warning: fisheye FOV {} deg exceeds what four cubemap faces cover; clamping to {} deg.\n",
            job.fisheyeFov, MaxFourFaceFisheyeFov);
        job.fisheyeFov = MaxFourFaceFisheyeFov;
    }
    // stb_image_write counts the bytes of an image with int. PNG is written by libpng
    const std::int64_t bytesPerPixel = job.format == "jpeg" ? 3 : 4;
    if (job.format != "png" && bytesPerPixel * job.resolution * job.resolution > std::numeric_limits<int>::max()) {
        reportCriticalError(std::format("An output resolution of {0}x{0} is too large for the {1} format", job.resolution, job.format));
        return EXIT_FAILURE;
    }

    if (job.verifyOnly) {
        return validateTextureSequences(job) ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    std::cout << "Using SGCT OpenGL stitch pipeline\n" << std::flush;
    bool framesSkipped = false;
    if (!runSgctOpenGlStitchJob(job, framesSkipped)) {
        std::cerr << "SGCT OpenGL stitch pipeline failed.\n";
        return EXIT_FAILURE;
    }

    // Distinct from failure: all frames were tried, but some could not be loaded or saved
    return framesSkipped ? ExitCodeFramesSkipped : EXIT_SUCCESS;
}

} // namespace

bool CStitch::Node::isNodeMode(int argc, char **argv)
{
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--node" || argument == "-tex" || argument == "-leftPath" || argument == "-rightPath") {
            return true;
        }
    }
    return false;
}

int CStitch::Node::run(int argc, char **argv)
{
    std::vector<std::string> arguments(argv + 1, argv + argc);
    arguments.erase(std::remove(arguments.begin(), arguments.end(), "--node"), arguments.end());

    try {
        return runStitchJob(parseArguments(arguments));
    }
    catch (const std::exception &exception) {
        reportCriticalError(exception.what());
        return EXIT_FAILURE;
    }
}
