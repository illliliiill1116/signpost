// The linearizability checker for histories written by ../history_recorder.c (see ../README.md).
//
// A tree of keys is linearizable if and only if the operations on each key are (linearizability is a local
// property), so the history is split by key and every key is checked on its own, in parallel, against a
// one-key model: the key is absent, or present with a value. Porcupine
// (github.com/anishathalye/porcupine) searches for an order of each key's operations, every operation
// taking effect at one moment between its call and its return, that explains every result.
//
// A scan is checked through what it saw of each key (the recorder writes one "scan" line per key): a key
// it returned with value v was that key's value at some moment of the call, and a key in the range it
// covered that it did not return was absent at some moment; both are exactly a get over the scan's
// interval, and the model takes them as one.
//
// Usage: checker [-timeout 60s] [-max-operations-per-key 40000] [-visualize-dir DIR] HISTORY
//
// The search keeps the set of operations linearized so far for every state it reaches, about n * n / 8
// bytes for n operations on one key (5 GB at 200000), with one key per CPU checked at a time; a key with
// more than -max-operations-per-key operations is refused rather than run out of memory. The recorder keeps
// each key's history short by moving to new keys every round.
//
// Exit status: 0 every key linearizable, 1 some key is not (the first few written as HTML timelines to
// -visualize-dir, which Porcupine's visualization shows step by step), 2 bad input, 3 the search ran out
// of time on some key without a verdict.
package main

import (
	"bufio"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/anishathalye/porcupine"
)

// The operation as called: get, put (with the value it writes), delete, or what a scan saw of the key
// (value: the scan's number within its client).
type operationInput struct {
	operation string
	value     uint64
}

// What it returned: get found / put inserted / delete removed (true), or not; and the value found, replaced
// or removed (0 when there was none).
type operationOutput struct {
	result bool
	value  uint64
}

// One key's state.
type keyState struct {
	present bool
	value   uint64
}

var keyModel = porcupine.Model{
	Init: func() interface{} { return keyState{} },
	Step: func(stateValue, inputValue, outputValue interface{}) (bool, interface{}) {
		state := stateValue.(keyState)
		input := inputValue.(operationInput)
		output := outputValue.(operationOutput)
		switch input.operation {
		case "get", "scan":
			ok := output.result == state.present && (!state.present || output.value == state.value)
			return ok, state
		case "put":
			ok := output.result == !state.present && (!state.present || output.value == state.value)
			return ok, keyState{present: true, value: input.value}
		default: // delete
			ok := output.result == state.present && (!state.present || output.value == state.value)
			return ok, keyState{}
		}
	},
	Hash: func(stateValue interface{}) uint64 {
		state := stateValue.(keyState)
		if !state.present {
			return 0
		}
		return state.value*0x9E3779B97F4A7C15 | 1
	},
	DescribeOperation: func(inputValue, outputValue interface{}) string {
		input := inputValue.(operationInput)
		output := outputValue.(operationOutput)
		switch input.operation {
		case "get":
			if !output.result {
				return "get -> absent"
			}
			return fmt.Sprintf("get -> %#x", output.value)
		case "scan":
			if !output.result {
				return fmt.Sprintf("scan %d -> not returned", input.value)
			}
			return fmt.Sprintf("scan %d -> %#x", input.value, output.value)
		case "put":
			if output.result {
				return fmt.Sprintf("put %#x -> inserted", input.value)
			}
			return fmt.Sprintf("put %#x -> replaced %#x", input.value, output.value)
		default:
			if !output.result {
				return "delete -> absent"
			}
			return fmt.Sprintf("delete -> removed %#x", output.value)
		}
	},
	DescribeState: func(stateValue interface{}) string {
		state := stateValue.(keyState)
		if !state.present {
			return "absent"
		}
		return fmt.Sprintf("%#x", state.value)
	},
}

// keyBytes holds every key's bytes in hex, by the id the history names it with.
var keyBytes = map[string]string{}

// readHistory returns the operations of every key (by id), and the history's header line.
func readHistory(path string) (map[string][]porcupine.Operation, string, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, "", err
	}
	defer file.Close()
	byKey := map[string][]porcupine.Operation{}
	header := ""
	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 1<<20), 1<<20)
	for lineNumber := 1; scanner.Scan(); lineNumber++ {
		line := scanner.Text()
		if strings.HasPrefix(line, "#") {
			header = line
			continue
		}
		fields := strings.Split(line, "\t")
		if len(fields) == 3 && fields[0] == "key" {
			keyBytes[fields[1]] = fields[2]
			continue
		}
		if len(fields) != 8 {
			return nil, "", fmt.Errorf("%s:%d: %d fields, expected 8", path, lineNumber, len(fields))
		}
		numbers := make([]int64, 0, 6)
		for _, index := range []int{0, 3, 4, 5, 6, 7} {
			number, err := strconv.ParseUint(fields[index], 10, 64)
			if err != nil {
				return nil, "", fmt.Errorf("%s:%d: field %d: %v", path, lineNumber, index+1, err)
			}
			numbers = append(numbers, int64(number))
		}
		operation := fields[1]
		if operation != "get" && operation != "put" && operation != "delete" && operation != "scan" {
			return nil, "", fmt.Errorf("%s:%d: unknown operation %q", path, lineNumber, operation)
		}
		key := fields[2]
		if _, known := keyBytes[key]; !known {
			return nil, "", fmt.Errorf("%s:%d: key %s has no key line", path, lineNumber, key)
		}
		byKey[key] = append(byKey[key], porcupine.Operation{
			ClientId: int(numbers[0]),
			Input:    operationInput{operation: operation, value: uint64(numbers[1])},
			Output:   operationOutput{result: numbers[2] == 1, value: uint64(numbers[3])},
			Call:     numbers[4],
			Return:   numbers[5],
		})
	}
	return byKey, header, scanner.Err()
}

// checkUniqueValues makes sure no two puts of a key write the same value, which the model relies on to tell
// writes apart (the recorder guarantees it; a history that breaks it would be checked too leniently).
func checkUniqueValues(byKey map[string][]porcupine.Operation) error {
	for key, operations := range byKey {
		seen := map[uint64]bool{}
		for _, operation := range operations {
			input := operation.Input.(operationInput)
			if input.operation != "put" {
				continue
			}
			if seen[input.value] {
				return fmt.Errorf("key %s: two puts write %#x", key, input.value)
			}
			seen[input.value] = true
		}
	}
	return nil
}

// keyLabel is the key with this id: as text when it is printable (string keys), else in hex.
func keyLabel(id string) string {
	hexKey := keyBytes[id]
	bytes := make([]byte, 0, len(hexKey)/2)
	for i := 0; i+1 < len(hexKey); i += 2 {
		b, err := strconv.ParseUint(hexKey[i:i+2], 16, 8)
		if err != nil || b < 0x20 || b > 0x7E {
			return "0x" + hexKey
		}
		bytes = append(bytes, byte(b))
	}
	return string(bytes)
}

func main() {
	timeout := flag.Duration("timeout", 60*time.Second, "search time per key before giving up on a verdict")
	maxPerKey := flag.Int("max-operations-per-key", 40000, "refuse a history with more operations than this on one key")
	visualizeDir := flag.String("visualize-dir", "", "write an HTML timeline of each failing key here (at most 3)")
	flag.Parse()
	if flag.NArg() != 1 {
		fmt.Fprintln(os.Stderr, "usage: checker [-timeout 60s] [-max-operations-per-key 40000] [-visualize-dir DIR] HISTORY")
		os.Exit(2)
	}
	started := time.Now()
	byKey, header, err := readHistory(flag.Arg(0))
	if err == nil {
		err = checkUniqueValues(byKey)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}

	keys := make([]string, 0, len(byKey))
	total := 0
	for key, operations := range byKey {
		if len(operations) > *maxPerKey {
			fmt.Fprintf(os.Stderr, "key %s has %d operations, more than -max-operations-per-key %d: record more rounds or keys\n",
				keyLabel(key), len(operations), *maxPerKey)
			os.Exit(2)
		}
		keys = append(keys, key)
		total += len(operations)
	}
	sort.Strings(keys)

	results := make([]porcupine.CheckResult, len(keys))
	work := make(chan int)
	var workers sync.WaitGroup
	for w := 0; w < runtime.NumCPU(); w++ {
		workers.Add(1)
		go func() {
			defer workers.Done()
			for index := range work {
				results[index] = porcupine.CheckOperationsTimeout(keyModel, byKey[keys[index]], *timeout)
			}
		}()
	}
	for index := range keys {
		work <- index
	}
	close(work)
	workers.Wait()

	var illegal, unknown []string
	for index, result := range results {
		switch result {
		case porcupine.Illegal:
			illegal = append(illegal, keys[index])
		case porcupine.Unknown:
			unknown = append(unknown, keys[index])
		}
	}
	fmt.Printf("%s\n%d operations on %d keys checked in %.1f s: %d linearizable, %d not, %d without a verdict\n",
		header, total, len(keys), time.Since(started).Seconds(), len(keys)-len(illegal)-len(unknown), len(illegal), len(unknown))
	for index, key := range illegal {
		fmt.Printf("NOT LINEARIZABLE: key %s (%d operations)\n", keyLabel(key), len(byKey[key]))
		if *visualizeDir == "" || index >= 3 {
			continue
		}
		_, info := porcupine.CheckOperationsVerbose(keyModel, byKey[key], *timeout)
		path := filepath.Join(*visualizeDir, "key-"+key+".html")
		if err := os.MkdirAll(*visualizeDir, 0o755); err == nil {
			err = porcupine.VisualizePath(keyModel, info, path)
		}
		if err != nil {
			fmt.Fprintln(os.Stderr, "visualization:", err)
		} else {
			fmt.Printf("    timeline: %s\n", path)
		}
	}
	for _, key := range unknown {
		fmt.Printf("NO VERDICT (timeout %v): key %s (%d operations)\n", *timeout, keyLabel(key), len(byKey[key]))
	}
	switch {
	case len(illegal) > 0:
		os.Exit(1)
	case len(unknown) > 0:
		os.Exit(3)
	}
}
