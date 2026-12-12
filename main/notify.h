#pragma once

/* Start the P4-86 delivery worker before network tasks. */
void notify_start(void);

/* Keep the local log and optionally send via ntfy/webhook.
 * May block under backpressure. Title should be plain ASCII. */
void notify_send(const char *title, const char *message);
