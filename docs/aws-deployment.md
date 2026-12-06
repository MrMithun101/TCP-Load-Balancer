# AWS deployment runbook

Status: configuration prepared; no live AWS deployment has been verified. Terraform validation checks schemas, not account permissions, regional capacity, bootstrapping, or actual deployment success.

## Infrastructure and cost

This demo creates **three `t3.small` EC2 instances**, three encrypted 16 GiB gp3 volumes, three public IPv4 addresses, a dedicated single-AZ VPC/subnet/Internet gateway, one private versioned S3 release bucket, CloudWatch log groups with seven-day retention, and IAM/SSM resources. All three instances use public addresses for outbound package downloads and AWS APIs; backend ingress remains restricted to the proxy security group. It uses no NAT gateway, managed load balancer, or Elastic IP. These are billable resources; check [EC2 pricing](https://aws.amazon.com/ec2/pricing/on-demand/), [VPC pricing](https://aws.amazon.com/vpc/pricing/), and your account before applying. Configure an account budget and destroy the demo when done. Do not assume free-tier coverage.

Default region is `ca-central-1`. The AMI and bootstrap target x86-64 Amazon Linux 2023, so keep an x86-64 instance type unless you also change the AMI and Compose binary architecture. One proxy and one AZ are deliberate demo limitations.

## Initial deployment

Requires Terraform 1.6+, Python 3.9+, AWS CLI v2, credentials with permission to provision the described resources, and a public IPv4 address from which to test.

From the repository root:

```bash
export AWS_PROFILE=your-profile
aws sts get-caller-identity
python3 tools/package_release.py
cp infra/terraform/terraform.tfvars.example infra/terraform/terraform.tfvars
# Edit client_cidr to your actual public IPv4 /32 and select your region.
terraform -chdir=infra/terraform init
terraform -chdir=infra/terraform fmt -check
terraform -chdir=infra/terraform validate
terraform -chdir=infra/terraform plan -out=demo.tfplan
# Review the exact resources and account before applying.
terraform -chdir=infra/terraform apply demo.tfplan
terraform -chdir=infra/terraform output
```

The package uses an explicit source allowlist; credentials, `.git`, Terraform state, and local binaries are excluded. Terraform uploads the initial release under its SHA-256 digest. EC2 instances install Docker and a checksum-verified Compose release, download and verify the source archive using their instance role, then build their respective containers. Initial boot and image builds take time after Terraform finishes. The proxy readiness check waits up to two minutes for backend reachability after its build.

State and `terraform.tfvars` are ignored by Git. Protect the local state and keep it for cleanup; do not publish it. The demo uses local state. For multi-user operations, configure an encrypted remote state backend with locking.

Verify the expected account, region, instance IDs, and SSM managed-node status in the AWS console. Connect with [Systems Manager Session Manager](https://docs.aws.amazon.com/systems-manager/latest/userguide/session-manager.html) to inspect `/var/log/cloud-init-output.log`, `/etc/tcp-lb.env`, `docker ps`, and `docker logs tcp-lb-proxy-1`. Backend containers are named `tcp-lb-backend`.

```bash
# Set this to the actual proxy_url Terraform output.
python3 tools/benchmark.py --url http://PROXY_PUBLIC_IP:8080/ \
  --requests 3000 --concurrency 16 --keep-alive --output benchmarks/ec2.json
```

The client must use the allowed `/32`. Only port 8080 has client ingress. If the IP changes, update `client_cidr` and review/apply the plan again.

## Metrics and logs

Application logs use Docker's `awslogs` driver and the Terraform `application_log_group` output. Metrics are scraped by Prometheus on the proxy host; they are not automatically sent to CloudWatch Metrics. Prometheus stores seven days of samples in a Docker volume on the proxy EC2 disk, without an off-host backup.

Use the AWS CLI Session Manager plugin to forward Prometheus locally:

```bash
aws ssm start-session --target PROXY_INSTANCE_ID \
  --document-name AWS-StartPortForwardingSession \
  --parameters '{"portNumber":["9095"],"localPortNumber":["9095"]}'
```

Open [localhost:9095](http://localhost:9095). Use the same command with remote/local port 9090 for `/metrics`, `/healthz`, and `/readyz`. Do not add public security group rules for these ports. Alert rules are included, but sending notifications requires Alertmanager setup.

## GitHub Actions deployment

The deployment uses [GitHub OIDC](https://docs.github.com/en/actions/how-tos/secure-your-work/security-harden-deployments/oidc-in-aws) and [SSM Run Command](https://docs.aws.amazon.com/systems-manager/latest/userguide/run-command.html), without stored AWS access keys or SSH ingress.

1. Push the reviewed changes to your repository and confirm the **Build and test** workflow passes.
2. Create the account's GitHub OIDC identity provider if one does not already exist: issuer `https://token.actions.githubusercontent.com`, audience `sts.amazonaws.com`. Supply its ARN in `github_oidc_provider_arn`.
3. Create a GitHub environment named `production`, restrict its deployment branches to `main`, and configure reviewers if desired.
4. Set `github_oidc_subject` to the **exact subject claim** for this repository's `production` environment. The conventional form is `repo:MrMithun101/TCP-Load-Balancer:environment:production`; repositories using immutable OIDC subjects include owner/repository IDs. Verify the current format before writing the trust policy. Do not broaden it to a wildcard.
5. Review and apply Terraform again to create the optional deployment role. The role can upload only to this bucket's `releases/` prefix and invoke only this deployment document on the three managed instances.
6. Add the following GitHub environment variables from Terraform outputs:

| Variable | Value |
| --- | --- |
| `AWS_REGION` | Your selected region |
| `AWS_DEPLOY_ROLE_ARN` | `github_deploy_role_arn` |
| `RELEASE_BUCKET` | `release_bucket` |
| `DEPLOY_DOCUMENT` | `ssm_document` |
| `PROXY_INSTANCE_ID` | `proxy_instance_id` |
| `BACKEND_INSTANCE_IDS` | The two `backend_instance_ids`, comma-separated |
| `DEPLOY_LOG_GROUP` | `deployment_log_group` |

7. Dispatch **Deploy to EC2** from `main`. It tests the source, uploads a source release artifact, assumes the role, uploads the archive to S3, deploys the backends, then deploys the proxy. The remote script verifies SHA-256 and returns success only after its local health/readiness check succeeds. Inspect the workflow and CloudWatch deployment log group.

SSM command invocations are eventually consistent; the deployment tool polls for them and checks terminal status. A failed deploy stops the workflow. It does not automatically roll back. Deploys restart containers and interrupt established sessions. Retain the previous archive and rerun `tools/deploy.py` with it to roll back manually. All instances have a deployment lock to avoid simultaneous local updates. Old images and source releases are retained; monitor disk usage and remove old versions intentionally after a successful rollout.

Terraform's initial source hash is part of user data. Applying Terraform after regenerating that initial bundle can replace instances. Use the Actions/SSM release path for routine application updates; reserve Terraform for reviewed infrastructure changes. Changes to the bootstrap/deployer itself require a separate reviewed infrastructure update.

## Failure demonstration on EC2

Keep a metrics/Prometheus tunnel open. Use Session Manager on one backend to run `sudo docker stop tcp-lb-backend`. Observe that backend's `tcp_lb_backend_up` becomes 0 and run the HTTP benchmark against the proxy again. Surviving backends should serve new connections after convergence. Restart with `sudo docker start tcp-lb-backend`, observe its health becomes 1, and confirm its `X-Backend` response header reappears. Existing sessions to the stopped backend may fail and cannot be migrated.

Record timestamps, health interval, instance types, workload, success/error counts, latency percentiles, and time to re-entry. This exercise is manual so it targets only a deliberately selected demo instance. Commit sanitized reports rather than account state or credentials. Only then describe the service as deployed on EC2 in a resume.

## Cleanup

```bash
terraform -chdir=infra/terraform plan -destroy -out=destroy.tfplan
# Review this plan, then remove the demo resources.
terraform -chdir=infra/terraform apply destroy.tfplan
```

The dedicated release bucket has `force_destroy = true`, so destroying this stack deletes all versions of its release archives. Preserve any evidence you need first. Check the console for leftover resources and disable/remove the GitHub deployment environment variables afterward. An account OIDC provider supplied to Terraform is external to this stack and is not deleted.
