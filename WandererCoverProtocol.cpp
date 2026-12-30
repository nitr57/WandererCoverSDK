/* *******************************************************************************
 * MIT License
 *
 * Copyright (c) 2025-2026 Nico Trost
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 * **************************************************************************** */

#include "WandererCoverProtocol.h"
#include "WandererCoverLogging.h"
#include <cmath>
#include <cstring>
#include <cstdio>
#include <memory>
#include <chrono>
#include <thread>

namespace WandererCover
{
    bool SendCommand(std::shared_ptr<Device> device, const char *command)
    {
        if (!device || !device->port || !device->port->IsOpen())
        {
            WC_DEBUG("SendCommand: device=%p, port=%p, isOpen=%d",
                     device.get(), device ? device->port.get() : nullptr,
                     device && device->port ? device->port->IsOpen() : 0);
            return false;
        }

        // 100 ms delay
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        WC_DEBUG("SendCommand: Writing '%s'", command);
        if (!device->port->Write((const unsigned char *)command, strlen(command)))
        {
            WC_DEBUG("SendCommand: Write failed");
            return false;
        }

        return true;
    }

    /* How close to its target angle the cover counts as having arrived, the
     * same tolerance WCCoverGetStatus uses for its open and closed states */
    static const float kArrivedToleranceDeg = 1.0f;

    /* The device stops broadcasting status while it moves. A status message
     * away from the target may therefore be one sent before the move started,
     * or the first one after it: that can still be off the end and settle
     * within about 3 s. Only a cover that has kept broadcasting for this long
     * has really stopped there. */
    static const int kStopConfirmMs = 5000;

    /* A longer pause than this between two status messages means the cover was
     * moving in between. A shorter move shows in the position. */
    static const int kBroadcastGapMs = 5000;

    /* A status message sent before the device processed a new set angle still
     * has the old one. Ignore a different angle for this long. */
    static const int kAngleConfirmMs = 3000;

    /* Angles outside of this range, in degrees, are transmission errors, e.g. a
     * lost decimal point */
    static const float kMinAngle = -90.0f;
    static const float kMaxAngle = 450.0f;

    /* Longest a blocked listener read can delay StopStatusListener */
    static const int kListenerSliceMs = 200;

    /* True if a status message arriving now with the given position ends the
     * current move. Caller holds stateMutex and has not updated lastStatusTime
     * yet. */
    static bool EndsMove(Device &device, float position, std::chrono::steady_clock::time_point now)
    {
        auto atTarget = [&device](float angle) { return std::fabs(angle - device.moveTargetAngle) <= kArrivedToleranceDeg; };

        /* Two readings at the target are not a move, on whichever side of it */
        bool moved = std::fabs(position - device.broadcastPosition) > kArrivedToleranceDeg &&
                     !(atTarget(position) && atTarget(device.broadcastPosition));
        if (device.lastStatusTime < device.movingSince ||
            now - device.lastStatusTime > std::chrono::milliseconds(kBroadcastGapMs) || moved)
        {
            device.broadcastingSince = now;
            device.broadcastPosition = position;
        }

        /* At the target the move is done, also if the cover was already there.
         * Not if it interrupted another move, though: the cover may be about to
         * leave this position with that first move. */
        if (!device.moveInterruptedMove && atTarget(position))
        {
            return true;
        }

        return now - device.broadcastingSince >= std::chrono::milliseconds(kStopConfirmMs);
    }

    /* False for NaN, too */
    static bool IsPlausibleAngle(float angle)
    {
        return angle >= kMinAngle && angle <= kMaxAngle;
    }

    /* Take over a set angle the device reports, unless the message is older
     * than the angle sent last. Caller holds stateMutex. */
    static void UpdateSetAngle(float &angle, std::chrono::steady_clock::time_point &setTime, float reported,
                               std::chrono::steady_clock::time_point now)
    {
        bool confirmed = std::fabs(reported - angle) < 0.05f;
        if (confirmed || now - setTime > std::chrono::milliseconds(kAngleConfirmMs))
        {
            angle = reported;
            setTime = std::chrono::steady_clock::time_point();
        }
    }

    /* Message parsing helper functions */
    static void ParseStatusMessage(Device* device, const char *buffer)
    {
        int firmware, heaterPower, brightness, asiairControl = 0;
        float voltage, closePosition, openPosition, currentPosition;
        char model[8];
        int end = 0;
        int parsed;
        {
            ClassicNumericLocale numericLocale;

            // Try parsing with asiairControl field (newer firmware). %n after the
            // last 'A' rejects messages that were cut short.
            parsed = sscanf(buffer,
                            "WandererCover%7[^A]A%dA%fA%fA%fA%fA%dA%dA%dA%n",
                            model,
                            &firmware,
                            &closePosition,
                            &openPosition,
                            &currentPosition,
                            &voltage,
                            &brightness,
                            &heaterPower,
                            &asiairControl,
                            &end);

            // If that fails, try parsing without asiairControl field (older firmware)
            if (parsed != 9 || end == 0)
            {
                asiairControl = 0;  // Default value for older firmware
                end = 0;
                parsed = sscanf(buffer,
                                "WandererCover%7[^A]A%dA%fA%fA%fA%fA%dA%dA%n",
                                model,
                                &firmware,
                                &closePosition,
                                &openPosition,
                                &currentPosition,
                                &voltage,
                                &brightness,
                                &heaterPower,
                                &end);
                if (end == 0)
                {
                    parsed = 0;
                }
            }
        }
        
        if (parsed < 8)
        {
            return;
        }

        if (!IsPlausibleAngle(closePosition) || !IsPlausibleAngle(openPosition) || !IsPlausibleAngle(currentPosition))
        {
            WC_DEBUG("ParseStatusMessage: Ignoring implausible angles in '%s'", buffer);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(device->stateMutex);
            auto now = std::chrono::steady_clock::now();
            device->modelType = std::string(model);
            device->firmwareVersion = firmware;
            UpdateSetAngle(device->closePositionAngle, device->closeAngleSetTime, closePosition, now);
            UpdateSetAngle(device->openPositionAngle, device->openAngleSetTime, openPosition, now);
            device->currentPositionAngle = currentPosition;
            device->brightness = brightness;
            device->asiairControl = asiairControl;

            // Heater power
            switch (heaterPower)
            {
            case 0:
                device->heaterPower = 0;
                break;
            case 50:
                device->heaterPower = 1;
                break;
            case 100:
                device->heaterPower = 2;
                break;
            case 150:
                device->heaterPower = 3;
                break;
            }

            if (device->isMoving && EndsMove(*device, currentPosition, now))
            {
                device->isMoving = false;
            }
            device->lastStatusTime = now;
        }

        {
            std::lock_guard<std::mutex> lock(device->handshakeMutex);
            device->handshakePending = false;
        }
        device->handshakeCV.notify_all();
    }

    /* True if a line without a cover status names another device: the other
     * Wanderer products and the WandererBoxes start their status with their
     * name, too. Such a port needs no further waiting. Only complete names
     * count, anything else may be a garbled status of this device. */
    static bool NamesOtherDevice(const char *line, int len)
    {
        for (const char *name : {"WandererTilter", "WandererRotator", "WandererEclipse", "WandererDewTerminator",
                                 "ZXWBProV3A", "ZXWBPlusV3A", "UltimateV2A", "PlusV2A"})
        {
            if (memmem(line, len, name, strlen(name)))
            {
                return true;
            }
        }
        return false;
    }

    /* Background listener thread body for status messages */
    static void StatusListenerThreadBody(Device* device)
    {
        char buffer[256];
        static const char kPrefix[] = "WandererCover";
        const size_t prefixLen = sizeof(kPrefix) - 1;

        while(device->statusListenerRunning)
        {
            if (!device->port || !device->port->IsOpen())
            {
                WC_DEBUG("StatusListener: Port not open, exiting");
                break;
            }

            /* Short slices so StopStatusListener (Close) is never delayed long */
            bool ioError = false;
            int len = device->port->ReadMessage((unsigned char *)buffer, sizeof(buffer), '\n', kListenerSliceMs, ioError);
            if (len > 0)
            {
                /* Status message. Use the last "WandererCover" in the line: after
                 * power-up the first line may start with junk bytes (possibly
                 * NULs, hence memmem), and a port opened mid-broadcast yields a
                 * truncated message followed by a complete one. */
                const char *status = nullptr;
                for (const char *p = buffer; p < buffer + len;)
                {
                    const char *found = (const char *)memmem(p, buffer + len - p, kPrefix, prefixLen);
                    if (!found)
                        break;
                    status = found;
                    p = found + 1;
                }

                if (status)
                {
                    ParseStatusMessage(device, status);
                }
                else if (device->handshakePending && NamesOtherDevice(buffer, len))
                {
                    WC_DEBUG("StatusListener: Another device answers on this port");
                    {
                        std::lock_guard<std::mutex> lock(device->handshakeMutex);
                        device->otherDevice = true;
                    }
                    device->handshakeCV.notify_all();
                }
            }
            else if (ioError)
            {
                /* e.g. the device was unplugged - nothing more will arrive */
                WC_ERROR("StatusListener: Serial port error, device disconnected?");
                break;
            }

            {
                std::lock_guard<std::mutex> lock(device->stateMutex);
                if (device->isMoving && std::chrono::steady_clock::now() > device->moveDeadline)
                {
                    WC_ERROR("StatusListener: The cover did not finish its move in time");
                    device->isMoving = false;
                }
            }
        }
    }

    /* Background listener thread function for status messages */
    static void StatusListenerThreadFunc(Device* device)
    {
        try
        {
            StatusListenerThreadBody(device);
        }
        catch (...)
        {
            /* An exception escaping a std::thread would call std::terminate */
            WC_ERROR("StatusListener: unexpected exception, stopping");
        }

        try
        {
            std::lock_guard<std::mutex> lock(device->stateMutex);
            device->isMoving = false;
        }
        catch (...)
        {
        }
        device->statusListenerRunning = false;
        try
        {
            /* A handshake waits in vain now. The lock makes sure that it is
             * either waiting already or sees the flag. */
            std::lock_guard<std::mutex> lock(device->handshakeMutex);
        }
        catch (...)
        {
        }
        device->handshakeCV.notify_all();
        WC_DEBUG("StatusListener: exiting");
    }

    void StartStatusListener(std::shared_ptr<Device> device)
    {
        if (!device)
        {
            return;
        }

        /* Stop any existing listener and join it before starting a new one */
        device->statusListenerRunning = false;
        if (device->statusListenerThread.joinable())
            device->statusListenerThread.join();

        /* Start new listener thread */
        device->statusListenerRunning = true;
        device->statusListenerThread = std::thread(StatusListenerThreadFunc, device.get());
        WC_DEBUG("StartStatusListener: Listener thread started");
    }

    void StopStatusListener(std::shared_ptr<Device> device)
    {
        if (!device)
        {
            return;
        }

        /* Signal listener thread to stop and join it */
        device->statusListenerRunning = false;
        if (device->statusListenerThread.joinable())
            device->statusListenerThread.join();
        WC_DEBUG("StopStatusListener: Listener stopped");
    }
} /* namespace WandererCover */
