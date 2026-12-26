#!/bin/sh
# An --outbox for friday_deploy.oops: one request line in, one rude awakening out.
# Exit 0 means "delivered", so only say so once the request has been read.
IFS= read -r request || exit 1
printf '%s\n' \
    '============================================================' \
    "PAGER ALERT (5:01 PM FRIDAY): $request" \
    'On-call has been woken up. There is no un-ringing this bell.' \
    '============================================================'
