package main

import (
	"testing"

	"github.com/anishathalye/porcupine"
)

// The model on small hand-written histories of one key (a "scan" is what a scan saw of it): the checker
// must accept what a linearizable tree can do and refuse what it cannot, or a passing run would mean nothing.

func operation(client int, name string, input uint64, result bool, output uint64, call, ret int64) porcupine.Operation {
	return porcupine.Operation{ClientId: client, Input: operationInput{operation: name, value: input},
		Output: operationOutput{result: result, value: output}, Call: call, Return: ret}
}

func TestModel(t *testing.T) {
	cases := []struct {
		name         string
		linearizable bool
		history      []porcupine.Operation
	}{
		{"sequential put, get, delete, get", true, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(0, "get", 0, true, 1, 2, 3),
			operation(0, "delete", 0, true, 1, 4, 5),
			operation(0, "get", 0, false, 0, 6, 7),
		}},
		{"a get overlapping a put may see either", true, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(1, "put", 2, false, 1, 2, 10),
			operation(2, "get", 0, true, 1, 3, 4),
			operation(2, "get", 0, true, 2, 5, 6),
		}},
		{"a stale read after the put returned", false, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(0, "put", 2, false, 1, 2, 3),
			operation(1, "get", 0, true, 1, 4, 5),
		}},
		{"a read that goes back to an older value", false, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(1, "put", 2, false, 1, 2, 20),
			operation(2, "get", 0, true, 2, 3, 4),
			operation(2, "get", 0, true, 1, 5, 6),
		}},
		{"a key still found after its delete returned", false, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(0, "delete", 0, true, 1, 2, 3),
			operation(1, "get", 0, true, 1, 4, 5),
		}},
		{"two inserts of one key both inserted", false, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 10),
			operation(1, "put", 2, true, 0, 0, 10),
		}},
		{"a scan overlapping a delete may miss the key", true, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(1, "delete", 0, true, 1, 2, 10),
			operation(2, "scan", 0, false, 0, 3, 4),
		}},
		{"a scan overlapping a put may return the old value", true, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(1, "put", 2, false, 1, 2, 10),
			operation(2, "scan", 0, true, 1, 3, 4),
		}},
		{"a scan missing a key present for the whole call", false, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(1, "scan", 0, false, 0, 2, 3),
			operation(0, "get", 0, true, 1, 4, 5),
		}},
		{"a scan returning a value overwritten before it was called", false, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(0, "put", 2, false, 1, 2, 3),
			operation(1, "scan", 0, true, 1, 4, 5),
		}},
		{"a put that replaced a value nobody wrote", false, []porcupine.Operation{
			operation(0, "put", 1, true, 0, 0, 1),
			operation(1, "put", 2, false, 7, 2, 3),
		}},
	}
	for _, c := range cases {
		if got := porcupine.CheckOperations(keyModel, c.history); got != c.linearizable {
			t.Errorf("%s: linearizable %v, expected %v", c.name, got, c.linearizable)
		}
	}
}
