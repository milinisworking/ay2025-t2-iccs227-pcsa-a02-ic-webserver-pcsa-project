#ifndef THREADPOOL_H
#define THREADPOOL_H

#include <pthread.h>
#include "queue.h"

typedef struct ServerConfig ServerConfig;

typedef struct {
    pthread_t     *threads;
    int            num_threads; 
    Queue          queue;         
    ServerConfig  *config;      
} ThreadPool;


void threadpool_init(ThreadPool *pool, int num_threads, ServerConfig *config);
int  threadpool_submit(ThreadPool *pool, Job job);
void threadpool_destroy(ThreadPool *pool);

#endif 