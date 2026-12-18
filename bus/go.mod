module github.com/antiartificial/aurora/bus

go 1.27.1

require (
	github.com/antiartificial/aurora/contracts/object v0.0.0
	golang.org/x/sys v0.49.0
)

replace github.com/antiartificial/aurora/contracts/object => ../contracts/object
