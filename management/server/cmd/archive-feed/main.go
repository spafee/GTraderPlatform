// Command archive-feed runs with no management database or venue credentials.
package main

import (
	"fmt"
	"gtrader/manager/internal/archivefeed"
	"os"
)

func main() {
	if len(os.Args) != 3 {
		os.Exit(2)
	}
	var err error
	switch os.Args[1] {
	case "follow":
		err = archivefeed.Follow(os.Args[2], os.Stdout)
	case "record":
		err = archivefeed.Record(os.Args[2], os.Stdin)
	default:
		os.Exit(2)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
