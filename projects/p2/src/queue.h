#ifndef QUEUE_H
#define QUEUE_H

#include <pthread.h>
#include <netinet/in.h>

typedef struct {
    int  conn_fd;
    char remote_addr[INET_ADDRSTRLEN];  /* dotted-decimal IP string */
} Job;

typedef struct QNode {
    Job          job;
    struct QNode *next;
} QNode;

typedef struct {
    QNode          *head;
    QNode          *tail;
    int             size;        
    int             shutdown;    
    pthread_mutex_t lock;
    pthread_cond_t  not_empty;   
} Queue;

void queue_init(Queue *q);
void queue_destroy(Queue *q);
int  queue_push(Queue *q, Job job);
int  queue_pop(Queue *q, Job *out);

void queue_shutdown(Queue *q);

#endif 