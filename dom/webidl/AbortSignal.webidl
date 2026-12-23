/* -*- Mode: IDL; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/.
 */

[Exposed=(Window,Worker),
 Func="AbortController::IsEnabled"]
interface AbortSignal : EventTarget {
  [NewObject] static AbortSignal abort(optional any reason);
  [NewObject] static AbortSignal timeout(unsigned long long milliseconds);
  
  readonly attribute boolean aborted;
  readonly attribute any reason;

  [Throws] void throwIfAborted();

  attribute EventHandler onabort;
};
