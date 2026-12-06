variable "region" {
  type    = string
  default = "ca-central-1"
}
variable "project" {
  type    = string
  default = "tcp-lb-demo"
  validation {
    condition     = can(regex("^[a-z][a-z0-9-]{2,24}$", var.project))
    error_message = "Use 3 to 25 lowercase letters, digits, or hyphens."
  }
}
variable "client_cidr" {
  description = "Your public IPv4 address as a /32; the only allowed client ingress."
  type        = string
  validation {
    condition     = can(cidrnetmask(var.client_cidr)) && can(regex("/32$", var.client_cidr))
    error_message = "Provide a valid IPv4 /32, such as 203.0.113.10/32."
  }
}
variable "instance_type" {
  type    = string
  default = "t3.small"
}
variable "release_file" {
  type        = string
  description = "Path relative to this Terraform directory, or absolute. Run package_release.py first."
  default     = "../../out/release.tgz"
}
variable "github_oidc_provider_arn" {
  type        = string
  description = "Existing account GitHub OIDC provider ARN. Leave empty to omit the CI deployment role."
  default     = ""
}
variable "github_oidc_subject" {
  type        = string
  description = "Exact GitHub OIDC sub claim for the production environment; verify immutable IDs if enabled."
  default     = ""
}
