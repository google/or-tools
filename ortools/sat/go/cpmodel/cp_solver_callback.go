// Copyright 2010-2025 Google LLC
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

package cpmodel

import (
	"runtime/cgo"
	"sync"
)

/*
#include <stdint.h>
*/
import "C"

type logCallbackState struct {
	mu sync.Mutex
	fn func(string)
}

//export goCpSolverLogCallback
func goCpSolverLogCallback(userData C.uintptr_t, message *C.char, messageLen C.int) {
	state, ok := cgo.Handle(userData).Value().(*logCallbackState)
	if !ok || state == nil || state.fn == nil {
		return
	}
	msg := C.GoStringN(message, messageLen)
	state.mu.Lock()
	defer state.mu.Unlock()
	state.fn(msg)
}
