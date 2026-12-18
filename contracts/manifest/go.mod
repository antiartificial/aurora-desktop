module github.com/antiartificial/aurora/contracts/manifest

go 1.27

require (
	github.com/BurntSushi/toml v1.6.0
	github.com/antiartificial/aurora/contracts/invoke v0.0.0
)

replace github.com/antiartificial/aurora/contracts/invoke => ../invoke
