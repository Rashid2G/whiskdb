variable "libvirt_uri" {
  description = "Libvirt connection URI (override with TF_VAR_libvirt_uri if SSH user/key differs)"
  type        = string
  default     = "qemu+ssh://rashid@100.117.99.112/system?keyfile=/home/rashid/.ssh/debian&no_verify=1"
}

variable "db_engine" {
  description = "Database engine under test: whiskdb, pgsql, or spacetimedb"
  type        = string
  default     = "whiskdb"

  validation {
    condition     = contains(["whiskdb", "pgsql", "spacetimedb"], var.db_engine)
    error_message = "db_engine must be one of: whiskdb, pgsql, spacetimedb."
  }
}

variable "storage_pool" {
  description = "Libvirt storage pool for ephemeral VM disks (/whisk-k6 on SSD)"
  type        = string
  default     = "whisk-k6"
}

variable "base_image_pool" {
  description = "Libvirt storage pool containing the base cloud image (/whisk-k6 on SSD)"
  type        = string
  default     = "whisk-k6"
}

variable "base_image_name" {
  description = "Base cloud image filename in base_image_pool"
  type        = string
  default     = "debian-13-genericcloud-amd64.qcow2"
}

variable "bridge_name" {
  description = "Host network bridge on debian"
  type        = string
  default     = "br0"
}

variable "ssh_pubkey_path" {
  description = "Path to SSH public key injected into VMs via cloud-init"
  type        = string
  default     = "/home/rashid/.ssh/debian.pub"
}

variable "db_vcpus" {
  type    = number
  default = 4
}

variable "db_memory_mb" {
  type    = number
  default = 6144
}

variable "db_disk_size_bytes" {
  type    = number
  default = 34359738368 # 32 GiB
}

variable "loadgen_vcpus" {
  type    = number
  default = 4
}

variable "loadgen_memory_mb" {
  type    = number
  default = 1536
}

variable "loadgen_disk_size_bytes" {
  type    = number
  default = 10737418240 # 10 GiB
}

variable "db_mac" {
  type    = string
  default = "52:54:00:b3:02:01"
}

variable "loadgen_mac" {
  type    = string
  default = "52:54:00:b3:02:02"
}
