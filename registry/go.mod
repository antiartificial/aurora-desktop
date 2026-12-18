module github.com/antiartificial/aurora/registry

go 1.27.1

require (
	github.com/antiartificial/aurora/bus v0.0.0
	github.com/antiartificial/aurora/contracts/invoke v0.0.0
)

require golang.org/x/sys v0.49.0 // indirect

replace github.com/antiartificial/aurora/bus => ../bus

replace github.com/antiartificial/aurora/contracts/invoke => ../contracts/invoke
