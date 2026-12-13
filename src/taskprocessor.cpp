#include "taskprocessor.h"

#include <QDebug>
#include <QThread>

#include <libvideo2x/logger_manager.h>

#include "taskconfig.h"

// Constructor
TaskProcessor::TaskProcessor(TaskConfig taskConfigs)
    : m_taskConfigs(taskConfigs)
    , m_videoProcessor(taskConfigs.procCfg,
                       taskConfigs.encCfg,
                       taskConfigs.vkDeviceIndex,
                       taskConfigs.hwDeviceType,
                       taskConfigs.benchmark)
{}

// Process Video Slot
void TaskProcessor::on_processVideo()
{
    // Start a thread to monitor progress while process_video is running
    std::atomic_bool processingFinished = false;

    QThread *progressUpdaterThread = QThread::create([this, &processingFinished]() {
        while (!processingFinished.load()) {
            QThread::msleep(100);
            if (m_videoProcessor.get_state() != video2x::VideoProcessorState::Paused
                && m_videoProcessor.get_total_frames() > 0) {
                emit on_progressUpdated(m_videoProcessor.get_total_frames(),
                                        m_videoProcessor.get_processed_frames(),
                                        m_videoProcessor.get_recovered_frames());
            }
        }
    });
    progressUpdaterThread->start();

    // Call the blocking process_video function (pure C function)
    bool processorReturn = m_videoProcessor.process_resumable(m_taskConfigs.inFname,
                                                            m_taskConfigs.outFname,
                                                            m_taskConfigs.resumeArtifact);

    // Signal that processing has finished, so the progress monitoring loop can stop
    processingFinished.store(true);
    progressUpdaterThread->quit();
    progressUpdaterThread->wait();
    delete progressUpdaterThread;

    // Emit finished signal to notify that the process has completed
    emit on_processingFinished(processorReturn, m_taskConfigs.inFname);
}
