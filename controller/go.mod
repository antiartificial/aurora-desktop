module github.com/antiartificial/aurora/controller

go 1.27.1

require (
	github.com/BurntSushi/toml v1.6.0
	github.com/antiartificial/aurora/bus v0.0.0
	github.com/antiartificial/aurora/contracts/invoke v0.0.0
	github.com/antiartificial/aurora/contracts/manifest v0.0.0
	github.com/antiartificial/aurora/contracts/plumb v0.0.0
	github.com/antiartificial/aurora/contracts/surface v0.0.0
)

require (
	github.com/antiartificial/aurora/contracts/object v0.0.0 // indirect
	golang.org/x/sys v0.49.0 // indirect
)

replace github.com/antiartificial/aurora/bus => ../bus

replace github.com/antiartificial/aurora/contracts/object => ../contracts/object

replace github.com/antiartificial/aurora/contracts/manifest => ../contracts/manifest

replace github.com/antiartificial/aurora/contracts/plumb => ../contracts/plumb

replace github.com/antiartificial/aurora/contracts/surface => ../contracts/surface

replace github.com/antiartificial/aurora/contracts/invoke => ../contracts/invoke
