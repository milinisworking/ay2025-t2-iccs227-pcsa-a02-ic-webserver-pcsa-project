#include <stdlib.h>
#include "queue.h"

void queue_init(Queue *q) {
    q->head     = NULL;
    q->tail     = NULL;
    q->size     = 0;
    q->shutdown = 0;
    pthread_mutex_init(&q->lock,      NULL);
    pthread_cond_init (&q->not_empty, NULL);
}

void queue_destroy(Queue *q) {
    QNode *cur = q->head;
    while (cur) {
        QNode *tmp = cur->next;
        free(cur);
        cur = tmp;
    }
    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy (&q->not_empty);
}

int queue_push(Queue *q, Job job) {
    QNode *node = malloc(sizeof(QNode));
    if (!node) return -1;

    node->job  = job;
    node->next = NULL;

    pthread_mutex_lock(&q->lock);

    if (q->tail)
        q->tail->next = node;
    else
        q->head = node;

    q->tail = node;
    q->size++;

    pthread_cond_signal(&q->not_empty);

    pthread_mutex_unlock(&q->lock);
    return 0;
}

int queue_pop(Queue *q, Job *out) {
    pthread_mutex_lock(&q->lock);

    while (q->size == 0 && !q->shutdown)
        pthread_cond_wait(&q->not_empty, &q->lock);

    if (q->shutdown && q->size == 0) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }

    QNode *node = q->head;
    q->head = node->next;
    if (!q->head)
        q->tail = NULL;
    q->size--;

    *out = node->job;
    free(node);

    pthread_mutex_unlock(&q->lock);
    return 0;
}

void queue_shutdown(Queue *q) {
    pthread_mutex_lock(&q->lock);
    q->shutdown = 1;
    pthread_cond_broadcast(&q->not_empty);   /* wake ALL sleeping workers */
    pthread_mutex_unlock(&q->lock);
}