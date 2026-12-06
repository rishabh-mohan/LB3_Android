#include "dxvk_cs.h"
#ifdef __ANDROID__
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#endif

namespace dxvk {
  
  DxvkCsChunk::DxvkCsChunk() {
    
  }
  
  
  DxvkCsChunk::~DxvkCsChunk() {
    this->reset();
  }
  
  
  void DxvkCsChunk::init(DxvkCsChunkFlags flags) {
    m_flags = flags;
  }


  void DxvkCsChunk::executeAll(DxvkContext* ctx) {
    auto cmd = m_head;
    
    if (m_flags.test(DxvkCsChunkFlag::SingleUse)) {
      m_commandOffset = 0;
      
      while (cmd != nullptr) {
        auto next = cmd->next();
        cmd->exec(ctx);
        cmd->~DxvkCsCmd();
        cmd = next;
      }

      m_head = nullptr;
      m_tail = nullptr;
    } else {
      while (cmd != nullptr) {
        cmd->exec(ctx);
        cmd = cmd->next();
      }
    }
  }
  
  
  void DxvkCsChunk::reset() {
    auto cmd = m_head;

    while (cmd != nullptr) {
      auto next = cmd->next();
      cmd->~DxvkCsCmd();
      cmd = next;
    }
    
    m_head = nullptr;
    m_tail = nullptr;

    m_commandOffset = 0;
  }
  
  
  DxvkCsChunkPool::DxvkCsChunkPool() {
    
  }
  
  
  DxvkCsChunkPool::~DxvkCsChunkPool() {
    for (DxvkCsChunk* chunk : m_chunks)
      delete chunk;
  }
  
  
  DxvkCsChunk* DxvkCsChunkPool::allocChunk(DxvkCsChunkFlags flags) {
    DxvkCsChunk* chunk = nullptr;

    { std::lock_guard<sync::Spinlock> lock(m_mutex);
      
      if (m_chunks.size() != 0) {
        chunk = m_chunks.back();
        m_chunks.pop_back();
      }
    }
    
    if (!chunk)
      chunk = new DxvkCsChunk();
    
    chunk->init(flags);
    return chunk;
  }
  
  
  void DxvkCsChunkPool::freeChunk(DxvkCsChunk* chunk) {
    chunk->reset();
    
    std::lock_guard<sync::Spinlock> lock(m_mutex);
    m_chunks.push_back(chunk);
  }
  
  
  DxvkCsThread::DxvkCsThread(const Rc<DxvkContext>& context)
  : m_context(context), m_thread([this] { threadFunc(); }) {
    
  }
  
  
  DxvkCsThread::~DxvkCsThread() {
    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      m_stopped.store(true);
    }
    
    m_condOnAdd.notify_one();
    m_thread.join();
  }
  
  
  void DxvkCsThread::dispatchChunk(DxvkCsChunkRef&& chunk) {
    bool wake = false;
    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      m_chunksQueued.push(std::move(chunk));
      m_chunksPending += 1;
      if (m_waiting) {
        m_waiting = false;
        wake = true;
      }
    }
    
    if (wake)
      m_condOnAdd.notify_one();
  }
  
  
  void DxvkCsThread::synchronize() {
    std::unique_lock<dxvk::mutex> lock(m_mutex);
    
    m_condOnSync.wait(lock, [this] {
      return !m_chunksPending.load();
    });
  }
  
  
  void DxvkCsThread::threadFunc() {
    env::setThreadName("dxvk-cs");
#ifdef __ANDROID__
    /* Pin dxvk-cs to the performance cluster when >= 2 big cores exist so GPU
     * command recording never crawls on 691 MHz LITTLE cores in either Perf or
     * Eco mode (in Eco mode, 30 FPS race-to-idle still sleeps >50% of each frame). */
    {
      long ncpu = sysconf(_SC_NPROCESSORS_CONF);
      if (ncpu > 2 && ncpu <= 32) {
        long freqs[32] = { 0 };
        long minFreq = 0, maxFreq = 0;
        for (long i = 0; i < ncpu; i++) {
          char path[128];
          snprintf(path, sizeof(path),
            "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", i);
          FILE* f = fopen(path, "r");
          if (f) {
            if (fscanf(f, "%ld", &freqs[i]) == 1 && freqs[i] > 0) {
              if (!minFreq || freqs[i] < minFreq) minFreq = freqs[i];
              if (freqs[i] > maxFreq) maxFreq = freqs[i];
            }
            fclose(f);
          }
        }
        if (maxFreq > minFreq + 100000) {
          cpu_set_t set;
          CPU_ZERO(&set);
          int bigCount = 0;
          for (long i = 0; i < ncpu; i++) {
            if (freqs[i] > minFreq + 100000) {
              CPU_SET(i, &set);
              bigCount++;
            }
          }
          if (bigCount >= 2)
            sched_setaffinity(0, sizeof(set), &set);
        }
      }
    }
#endif

    DxvkCsChunkRef chunk;

    try {
      while (!m_stopped.load()) {
        { std::unique_lock<dxvk::mutex> lock(m_mutex);
          if (chunk) {
            if (--m_chunksPending == 0)
              m_condOnSync.notify_one();
            
            chunk = DxvkCsChunkRef();
          }
          
          if (m_chunksQueued.size() == 0) {
            m_waiting = true;
            m_condOnAdd.wait(lock, [this] {
              return (m_chunksQueued.size() != 0)
                  || (m_stopped.load());
            });
            m_waiting = false;
          }
          
          if (m_chunksQueued.size() != 0) {
            chunk = std::move(m_chunksQueued.front());
            m_chunksQueued.pop();
          }
        }
        
        if (chunk)
          chunk->executeAll(m_context.ptr());
      }
    } catch (const DxvkError& e) {
      Logger::err("Exception on CS thread!");
      Logger::err(e.message());
    }
  }
  
}