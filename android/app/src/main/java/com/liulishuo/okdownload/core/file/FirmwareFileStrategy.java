/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Portions derived from OkDownload (MultiPointOutputStream.java):
 * Copyright (c) 2017 LingoChamp Inc.
 *
 * Modifications for iLEmu:
 * Copyright (c) iLEmu contributors.
 * Adapted MultiPointOutputStream close/flushProcess/ensureSync handling to
 * fix lost-wakeup sync waits and cancel-time SparseArray races in 1.0.7.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

package com.liulishuo.okdownload.core.file;

import android.os.SystemClock;
import android.util.SparseArray;
import com.liulishuo.okdownload.DownloadTask;
import com.liulishuo.okdownload.core.Util;
import com.liulishuo.okdownload.core.breakpoint.BreakpointInfo;
import com.liulishuo.okdownload.core.breakpoint.DownloadStore;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collection;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.locks.LockSupport;

/**
 * Keeps OkDownload's downloader and persisted breakpoints, fixing 1.0.7's
 * lost-wakeup sync wait and cancel-time SparseArray races in MultiPointOutputStream.
 */
public final class FirmwareFileStrategy extends ProcessFileStrategy {
    @Override public MultiPointOutputStream createProcessStream(
            final DownloadTask task, final BreakpointInfo info, final DownloadStore store) {
        return new MultiPointOutputStream(task, info, store) {
            {
                // MultiPointOutputStream mutates and clones noMoreStreamList across block,
                // cancel, and sync threads without synchronization.
                noMoreStreamList = new ArrayList<Integer>() {
                    @Override public synchronized boolean add(Integer value) {
                        return super.add(value);
                    }
                    @Override public synchronized boolean addAll(Collection<? extends Integer> values) {
                        return super.addAll(values);
                    }
                    @Override public synchronized boolean contains(Object object) {
                        return super.contains(object);
                    }
                    @Override public synchronized Object clone() {
                        return super.clone();
                    }
                };
            }

            @Override synchronized void close(int blockIndex) throws IOException {
                synchronized (noSyncLengthMap) {
                    final DownloadOutputStream outputStream = outputStreamMap.get(blockIndex);
                    if (outputStream != null) {
                        try {
                            outputStream.close();
                        } finally {
                            outputStreamMap.remove(blockIndex);
                        }
                        Util.d("MultiPointOutputStream", "OutputStream close task[" + task.getId()
                                + "] block[" + blockIndex + "]");
                    }
                }
            }

            @Override void inspectStreamState(StreamsState state) {
                synchronized (noSyncLengthMap) {
                    super.inspectStreamState(state);
                }
            }

            @Override void flushProcess() throws IOException {
                // Upstream 1.0.7 iterates outputStreamMap using noSyncLengthMap.size(), which
                // throws ArrayIndexOutOfBoundsException once any block has closed and removed
                // itself from outputStreamMap during pause/cancel or early block completion.
                final SparseArray<Long> increaseLengthMap;
                final SparseArray<AtomicLong> pendingMap;
                boolean success;
                synchronized (noSyncLengthMap) {
                    final int size = outputStreamMap.size();
                    increaseLengthMap = new SparseArray<>(size);
                    pendingMap = new SparseArray<>(size);
                    try {
                        for (int i = 0; i < size; i++) {
                            final int blockIndex = outputStreamMap.keyAt(i);
                            final AtomicLong pending = noSyncLengthMap.get(blockIndex);
                            final long noSyncLength = pending == null ? 0L : pending.get();
                            if (noSyncLength > 0) {
                                increaseLengthMap.put(blockIndex, noSyncLength);
                                pendingMap.put(blockIndex, pending);
                                final DownloadOutputStream outputStream = outputStreamMap.valueAt(i);
                                if (outputStream != null) {
                                    outputStream.flushAndSync();
                                }
                            }
                        }
                        success = true;
                    } catch (IOException ex) {
                        Util.w("MultiPointOutputStream",
                                "OutputStream flush and sync data to filesystem failed " + ex);
                        success = false;
                    }
                }
                if (success) {
                    final int increaseLengthSize = increaseLengthMap.size();
                    long allIncreaseLength = 0;
                    for (int i = 0; i < increaseLengthSize; i++) {
                        final int blockIndex = increaseLengthMap.keyAt(i);
                        final long noSyncLength = increaseLengthMap.valueAt(i);
                        store.onSyncToFilesystemSuccess(info, blockIndex, noSyncLength);
                        allIncreaseLength += noSyncLength;
                        pendingMap.valueAt(i).addAndGet(-noSyncLength);
                    }
                    allNoSyncLength.addAndGet(-allIncreaseLength);
                    lastSyncTimestamp.set(SystemClock.uptimeMillis());
                }
            }

            @Override void ensureSync(boolean noMoreStream, int blockIndex) {
                // In 1.0.7 the sync worker can finish before a block registers its parked
                // thread. Waiting on the Future also observes that already-finished worker.
                // DownloadChain.cancel() interrupts block threads before done(), so never
                // propagate RuntimeException out of ensureSync.
                final Future<?> pending = syncFuture;
                if (pending == null || pending.isDone()) return;
                boolean interrupted = false;
                try {
                    while (!pending.isDone()) {
                        final Thread syncThread = runSyncThread;
                        if (syncThread != null) {
                            LockSupport.unpark(syncThread);
                            if (!noMoreStream && !canceled) {
                                try {
                                    pending.get();
                                    return;
                                } catch (InterruptedException error) {
                                    interrupted = true;
                                    continue;
                                } catch (ExecutionException error) {
                                    recordSyncFailure(error);
                                    return;
                                }
                            }
                        }
                        try {
                            pending.get(50L, TimeUnit.MILLISECONDS);
                            return;
                        } catch (TimeoutException ignored) {
                        } catch (InterruptedException error) {
                            interrupted = true;
                        } catch (ExecutionException error) {
                            recordSyncFailure(error);
                            return;
                        }
                    }
                } finally {
                    if (interrupted) Thread.currentThread().interrupt();
                }
            }

            private void recordSyncFailure(ExecutionException error) {
                final Throwable cause = error.getCause();
                Util.w("MultiPointOutputStream", "Download synchronization failed: " + cause);
                if (syncException == null) {
                    syncException = cause instanceof IOException
                            ? (IOException) cause
                            : new IOException("Download synchronization failed", cause);
                }
            }
        };
    }
}
