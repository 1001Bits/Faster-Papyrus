Scriptname PapyrusVM Native Hidden
{ Advanced set of functions for manipulating the Papyrus VM, individual stack events, and other advanced internal logic }

; Returns current Papyrus VM API version. Use this to check if OpenPapyrusF4 is installed. Current API is 1.
; Available since API: 1
int Function GetPapyrusVMVersion() global native

; Acquires the Stack ID of the caller. Papyrus treats this as a signed int.
; Available since API: 1
int Function MyStackID() global native

; Spawns a shallow clone of the caller starting at the exact call site in the current function.
; After that function finishes for the clone, the clone stack terminates.
; Returns -1 on failure. On success, the clone receives 0 and the parent receives the clone's stack ID.
; Available since API: 1
int Function ShallowClone() global native
